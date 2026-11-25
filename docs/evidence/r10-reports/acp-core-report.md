# R10 ACP-Core 工作包报告（T2.1–T2.4）

| 项 | 内容 |
|---|---|
| 工作包 | acp-core（ACP 系统自嗅探 + 协议闭环） |
| 任务 | 共享任务 `task-46`；依据 39 §0.2/§2.2（ACP-R10-01/02/03）、40 §1.2、41 T2.1–T2.4、42 SR-24/SR-25/BR-85/BR-86/RAC-74/75/76 |
| 仓库 | `D:\DSh workspace\NotePad-LiteIDE`（git HEAD `0d79423` = v1.4.0，未 commit/checkout/reset，未改版本号） |
| 构建目录 | 仅 `build/acp`（Debug，VS2026 x64） |
| 结论 | T2.1/T2.2/T2.3/T2.4 客户端+服务端+协议侧全部落地；`npide_test_acp`(37 cases/559 assertions)、`npide_mock_acp_agent`、`npide_test_intel` 实测全绿；真实进程 `--acp-server` 端到端 PASS |

---

## 1. 缺陷真实性与证据（先核实再修）

逐行核对 v1.4.0（HEAD）源码，报告引用的部分行号已漂移，但**缺陷本体全部真实存在**：

| 缺陷 | HEAD 实证（文件:行） | 结论 |
|---|---|---|
| 零自动嗅探 / 无清单 / 无 Discovery | `resources/` 无 `acp/agents.json`；无 `AcpDiscovery`（HEAD 仅手填路径直启原型） | ✅ 属实 |
| `.cmd/.bat` npm 垫片不可启动 | `AcpClient.cpp:476-477` 拒收非绝对路径；`:552` 直接把路径交 `CreateProcessW`（Windows 下 `.cmd` 报 193）；LSP 侧 `LspManager.cpp` 已有静态解析但未复用 | ✅ 属实 |
| L2 信任根缺 WinGet/pnpm/bun/volta/fnm/Zed/Claude/OpenCode | `ToolchainTrustPolicy.cpp` `buildContext()` 的 `userToolRoots` 无这些目录 | ✅ 属实 |
| UTF-8 窄转换 | HEAD 实际 **8 处**：`AcpServer.cpp:178/216/286/300/426/460/466`（UTF-8 `std::string` 隐式转 `fs::path`）+ `AcpClient.cpp:512` `std::filesystem::path(options.workspaceRoot)`。报告称"13 处"中记的 App.cpp#L520 / wiring#L153 在 v1.4.0 已是 `PathFromUtf8`（行号漂移/九审已修），如实按 8 处修 | ⚠️ 部分行号过时，缺陷属实 |
| `session/request_permission` 默认 cancelled | HEAD `AcpClient.cpp` `HandleReverseRequest`：无回调即回 `cancelled`，AgentPanel 未绑定 | ✅ 属实 |
| `terminal/*` 半实现 | HEAD `:212-215` `terminal/output` 恒空、`release` 不回收；`:319-376` 忽略 `args`，`terminalCount` 只增 → 4 次锁死 | ✅ 属实 |
| `fs/read` 忽略 line/limit、`fs/write` 用磁盘旧内容 | HEAD `HandleReadTextFile` 全量返回；`HandleWriteTextFile` 仅 `ReadFileBounded(disk)` | ✅ 属实 |
| 阻塞反向请求占用唯一 stdout 线程 | HEAD 所有 reverse request 在单一接收线程同步处理（审批卡 10 分钟即卡死 `session/cancel`） | ✅ 属实 |
| `nextRequestId` 非原子 | HEAD `long long nextRequestId` 无锁自增 | ✅ 属实 |
| `JsonRpcId(null)` 与 `"id":0` 碰撞 | HEAD `FromJson(null){hasValue=true;number=0}`、`Key()=="n:0"`、`ToJson()→0` | ✅ 属实 |
| `NdjsonFramer` 超长未丢弃残余帧 | HEAD 超长 `return false`；`runAcpServer` 随后 `framer.reset()`，同 chunk 中后续合法帧被丢弃（本轮真实进程复现） | ✅ 属实 |
| `kAcpMaxSessionUpdates`/`kAcpCrashCircuitThreshold` 未接入 | HEAD 无任何引用点 | ✅ 属实 |
| `--acp-server` 硬编码 `workspaceTrusted=true` | HEAD `App.cpp:439` | ✅ 属实 |
| `AcpWorkspace` 拦截工作区内 build/dist/out/target | HEAD 直接走 `PathSanitizer::isBlacklistedDirectory`（含 build/dist/out/target） | ✅ 属实 |
| `AcpServer::WriteFile` 非原子 | HEAD 直接 `ofstream(path, trunc)` | ✅ 属实 |
| L3 审批 / 文件框过滤 | AgentPanel 原本无 `manuallyApproved`；`ShowOpenFileDialog` 仅源码扩展名 | ✅ 属实（**由 agent-panel 工作包修复**，本人只保证 AcpClient 侧 `manuallyApproved`/`permissionMode` API 与 L1/L2/L3 数据源） |

---

## 2. 交付内容

### T2.1 AcpAgentDiscovery（`src/acp/AcpDiscovery.cpp` 占位实现 → 真实实现，+560 行）

- **内嵌清单**：`resources/acp/agents.json`（7 条：claude-code-acp / gemini / codex-acp / opencode / goose / qwen / kiro-cli）经 `cmake/GenerateAcpManifest.cmake` 嵌入，`embeddedAgentsJson()`（lead 预置，保留复用）。
- **只读外部档案**：`%APPDATA%\NotePad-LiteIDE\acp-agents.json`、`%USERPROFILE%\.acp\agents.json`、`%APPDATA%\Zed\settings.json` 的 `agent_servers`（command 字符串/对象两种形态）、`%LOCALAPPDATA%\Zed\external_agents`（`.exe/.cmd/.bat`）。
- **环境探测**：`PATH` + `%APPDATA%\npm`、`%LOCALAPPDATA%\pnpm`、`%USERPROFILE%\.bun\bin`、`.cargo\bin`、`.local\bin`、`scoop\shims`、`%LOCALAPPDATA%\Microsoft\WinGet\Links`、`.claude\local`、`.opencode\bin`、`.volta\bin`、`%APPDATA%\.fnm`、`%LOCALAPPDATA%\fnm*`。`.cmd` 候选的 available 判定走 `BatchShimResolver` 静态解析（不执行）。
- **合并优先级**：SavedProfile(3) > UserManifest(2) > ZedExternal(1) > BuiltinTemplate(0) > EnvironmentProbe(0)；同一可执行文件去重保留最高优先级；排序 priority desc → id asc（确定性）。
- **信任标注**：新增 `ToolchainTrustPolicy::buildContextForDiscovery()`（无 AppPaths 的等价上下文），逐条给出 L1/L2/L3 + `available` + `needsApproval`；工作区内程序强制 L3；L2 根含 ACL 校验链（保留）。
- **零网络（RED-11）**：仅 `ifstream`/目录枚举/环境变量；测试对 `src/acp/AcpDiscovery.cpp` 做**源码静态扫描**断言无 `WinHttpOpen/InternetOpen/WSAStartup/http://...`。
- **`ResolveAcpLaunchProgram`**：裸命令名仅 PATH 安全解析；`.cmd/.bat` → `node.exe <entry>`；node 与 entry **分别**过 `PathSanitizer` + `ToolchainTrustPolicy`；失败 fail-closed（无 cmd.exe 回退）。`ProbeAcpProgramAvailable` 同步实现。

### T2.2 共享批处理垫片（`src/platform/BatchShimResolver.{hpp,cpp}` 新增）

- 从 `LspManager.cpp` **迁移（非复制）**：`IsBatchFile` / `PathDirectories` / `ResolveBatchShim` / `ResolveLaunch` / `ResolveCommandOnPath` / `ProbeExecutableIn`，含 UTF-8/GBK shim 解码、`%dp0%`/`%~dp0`/`%basedir%` 静态解析、REM 跳过、歧义/缺失 fail-closed、node.exe 必须是原生 PE。
- `LspManager.cpp`：删除 155 行旧实现（`parseShimEntryCandidates`/`decodeBatchShimText`/`resolveNodeExecutable`/…），`isBatchFile`/`pathDirectories`/`ResolveBatchShim`/`PlanLaunch` 改薄委托；**公共 `LspManager::ResolveBatchShim` 行为不变**，`npide_test_intel`（含 `intel_lsp_shim.cpp`）通过。已按指示 send_message 通知 lead "shim extraction done"。
- `AcpClient::start()`：裸命令名 → PATH 安全解析（拒绝 `..\\`、`C:\...`、相对名）；`.cmd/.bat` → 静态转 node.exe；node 与 entry 分别 PathSanitizer+TrustPolicy 校验；**全程无 cmd.exe/ShellExecute**（e2e 用 Toolhelp32 断言 0 个父进程为测试进程的 cmd.exe 子进程）。
- L3 审批与 `浏览…` 过滤器 `.exe;.cmd;.bat` 属 `AgentPanel.*`/`MainWindowAcpWiring.cpp`（agent-panel 已实现 `ConfirmUntrustedLaunch` + `ShowAgentProgramDialog`），本人提供 `AcpClientOptions.manuallyApproved`/`permissionMode`；精确补丁见 §6。

### T2.3 ACP 鲁棒性

- **UTF-8**：HEAD 实存 8 处隐式窄转换全部改 `npide::path::PathFromUtf8`（`AcpServer` 7 处 + `AcpClient::IsInsideWorkspace` 1 处）；中文目录/文件名端到端测试通过。
- **permission 真实接线**：`handlePermissionRequest` 已由 client 调用（未绑定 → 显式 cancelled，不静默批准）；反向请求移出接收线程（见下）。`permissionMode="readOnly"` 时 `fs/write_text_file`/`terminal/create` 直接拒绝。
- **terminal**：`AcpTerminalRequest` 增 `terminalId/outputByteLimit/output/exitCode/exited/timedOut`；`createTerminal` 回调改非 const 引用（旧 `const&` lambda 仍可编译）；新增可选 `killTerminal`；`terminal/output` 返回有界环形缓冲（默认 256 KiB，clamp 1 MiB），`terminal/wait_for_exit`（有界等待，worker 线程）、`terminal/kill`、`terminal/release` 删除终态并**释放 slot** → 6 轮 create/output/wait/release 实测通过（`kAcpMaxTerminals=4`）。
- **fs/read 行窗**：新增共享纯函数 `ApplyLineWindow()`（AcpProtocol），AcpClient 与 AcpServer 共用。
- **fs/write 旧文本 diff**：优先 `callbacks.readTextFile`（未保存实时缓冲），失败才回退磁盘。
- **线程模型**：`fs/write_text_file`/`session/request_permission`/`terminal/create`/`terminal/wait_for_exit` 派发到 detached worker（`shared_from_this` 保活、并发上限 3、`SendFrame` 已有 jobMutex 保护），接收线程继续收 `session/update` 与 `session/cancel`；`nextRequestId` 改 `std::atomic`；`stop()` 清空 terminal 表。
- **限额**：`session/update` 超过 `kAcpMaxSessionUpdates` 仅报一次协议错误后快速丢弃；`start()` 按 `kAcpCrashCircuitThreshold/WindowMs` 熔断（异常退出计数，`crashCount()` 暴露）。

### T2.4 `--acp-server` / 协议边界

- `App.cpp`：`serverOptions.workspaceTrusted = trust.trusted`（TrustStore 判定，替代硬编码 true）；启动时 `ToolchainCache::load()` → `buildManager->setSnapshot()`；`workspace/build` 使用结构化 `BuildPreset`（`BuildManager::makePresetTarget(activePreset)` + 可选 `debug` 覆盖）。
- `AcpWorkspace`：放行工作区内 `build/dist/out/target`（读写），保留 `.git/.ssh/.gnupg/.aws/.env` + `node_modules` 等敏感黑名单。
- `AcpServer::WriteFile`：同目录 `.<pid>-<seq>.tmp` + `MoveFileExW(MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)` 原子替换，失败清理临时文件（无残留）。
- `AcpProtocol`：`JsonRpcId` 增 `isNull`（`ToJson()→null`、`Key()=="z:null"`，与 `n:0`/`none:null` 三分）；`NdjsonFramer` 超长行进入 discarding 状态丢弃到 `\n` 后恢复；**且同一 chunk 中后续合法帧不再丢弃**（AcpClient/AcpServer 均改为先处理 lines 再报错）。

---

## 3. 真实测试记录（本次实际运行，未编造）

构建命令（仅 `build/acp`）：

```
cmake -S . -B build/acp -G "Visual Studio 18 2026" -A x64 -DNPIDE_BUILD_TESTS=ON \
  -DNPIDE_GRAMMAR_P1=ON -DNPIDE_GRAMMAR_COMPRESS=ON -DCMAKE_CONFIGURATION_TYPES=Debug \
  -DNPIDE_PYTHON=<venv python>
cmake --build build/acp --config Debug --parallel 6 \
  --target npide_test_acp npide_mock_acp_agent npide_test_intel NotePadLiteIDE
```

ctest 摘要（真实输出）：

```
Start  4: npide_test_intel .................   Passed   14.23 sec
Start 11: npide_test_acp ...................   Passed    2.75 sec
Start 13: npide_mock_acp_agent .............   Passed    0.02 sec
100% tests passed, 0 tests failed out of 3
Total Test time (real) =  17.00 sec
```

`npide_test_acp` 明细：`All tests passed (559 assertions in 37 test cases)`。
`npide_mock_acp_agent --self-test`：`mock_acp_agent self-test OK`。
全量 App 目标 `NotePadLiteIDE` 编译通过（验证 `src/app/App.cpp` 在本工作包改动后仍可链接；`npide_ui_obj` 同时编译通过）。

### 3.1 真实进程 `--acp-server` 端到端（非 mock 库调用）

脚本 `build/acp/_r10_acp_server_e2e.py` 驱动真实 `NotePadLiteIDE.exe --acp-server --portable --acp-workspace <ws>`（NDJSON stdin/stdout），结果 **PASS**：

- 非受信工作区：`fs/write_text_file` → `error -32000 "workspace is not trusted: writes are refused"`，磁盘无文件；
- `"id":null` 的 `session/new` → 回复 `"id":null` + `sessionId`（不再变成 0）；
- 4 MiB+ 超长帧 → 一条 `-32002` 限额错误，**同一批数据中的后续合法请求仍被应答**；
- 受信工作区（`trust.json` 注入）：`fs/write_text_file` 落盘成功、工作区内 `build/generated.cpp` 写入成功（build/ 放行）、`fs/read_text_file{line,limit}` 返回单行窗口；
- `--acp-print-caps` → `protocolVersion:1` 合法 JSON（stdout 无日志污染）。

---

## 4. 未覆盖 / 未验证（如实说明）

1. **真实 Claude Code / Gemini CLI / Codex / OpenCode / Goose / Qwen / Kiro 均未安装在本机**：全部 `.cmd` 直启、initialize/prompt、权限、terminal 验证均使用 `tests/mock/mock_acp_agent.cpp`（含 npm 垫片形态的 mock node 入口），**未做真实厂商 Agent 联调**。
2. **ASan/Release 下未复跑**（本工作包只按要求用 `build/acp` Debug 验证；ASan 需 lead/QA 统一跑）。
3. **`workspace/build` 真实编译**未在本机执行：隔离的 `--portable` 用户目录无 `toolchain-cache.json`，因此只验证了"信任门 + 快照加载代码路径 + 结构化预设接线 + 构建输出目录放行"，未验证实际拉起 MSVC 产物；单元测试用注入 `buildRunner` 覆盖 `AcpServer` 门禁。
4. **`AgentPanelHost.runTerminal` 尚不返回 output/exitCode**（见 §6 P1）：`terminal/output`、`wait_for_exit` 的真实 UI 数据链路需 agent-panel 接受补丁后才有 UI 可见输出；协议与服务端能力已完整并有单测。
5. **跨线程读 UI `tabs_`**（39 §0.2 第③条）仍在 wiring 层，属 agent-panel/lead 文件：精确补丁见 §6 P3，本包未直接修改。
6. **L3 审批 UI** 已由 agent-panel 实现（`ConfirmUntrustedLaunch` + `AcpClientOptions.manuallyApproved`），本包只做数据源（`trustLevel`/`needsApproval`）与客户侧 API，未改动其文件。

---

## 5. 体积影响

- 新增源文件：`src/acp/AcpDiscovery.cpp`（560 行）、`src/platform/BatchShimResolver.{hpp,cpp}`（~340 行）、测试 ~1000 行（不入产品 EXE）。
- `LspManager.cpp` **净减 155 行**（实现迁移到 platform，非复制）。
- 内嵌清单 `resources/acp/agents.json` 1.3 KB（7 模板，CMake 嵌入并去 CR）。
- 估算产品 `.text` 净增约 **+8～12 KB**（AcpDiscovery + AcpClient 线程/terminal + 协议修复，减去 LspManager 迁出），未实测打包 EXE；**需 lead / T4.2 在 Release 双产物上实测 `<= 6,500 KB`**（本机 Debug 构建不可比）。

---

## 6. 交给 lead / agent-panel 的精确接线补丁（本人不改这些文件）

> `MainWindowAcpWiring.cpp` 已由 agent-panel 独占；以下补丁请 lead 合并/转交。

### P1（RAC-75 terminal 输出链路）：`runTerminal` 回传受限输出 + 退出码

1. `src/ui/AgentPanel.hpp` 的 `AgentPanelHost::runTerminal` 签名改为：
```cpp
std::function<bool(const std::string& command,
                   const std::vector<std::string>& arguments,
                   const std::string& cwd,
                   std::string* output,
                   int* exitCode,
                   std::string* error)>
    runTerminal;
```
2. `src/ui/AgentPanel.cpp` `BuildCallbacks()`（现 ~L1069）把 `createTerminal` lambda 参数改为 `npide::acp::AcpTerminalRequest& request`（非 const，客户端 API 已允许；旧 `const&` 仍可编译但不填输出）：
```cpp
callbacks.createTerminal = [this](npide::acp::AcpTerminalRequest& request,
                                  std::string* error) {
    if (!allowTerminalEnabled.load()) { if (error) *error = "终端许可已关闭"; return false; }
    if (!host.runTerminal) { if (error) *error = "terminal execution is not enabled"; return false; }
    if (!host.runTerminal(request.command, request.arguments, request.cwd,
                          &request.output, &request.exitCode, error)) return false;
    request.exited = true;      // host 回执为同步 ProcessRunner::run
    return true;
};
// 可选：callbacks.killTerminal = [this](const std::string&) { return false; };
```
3. `src/ui/MainWindowAcpWiring.cpp` `host.runTerminal`（现 ~L150）在 `ProcessRunner::run` 成功后补：
```cpp
if (output != nullptr) {
    *output = npide::ProcessRunner::decodeOutput(result.stdoutBytes);
    const std::string errText = npide::ProcessRunner::decodeOutput(result.stderrBytes);
    if (!errText.empty()) { if (!output->empty()) output->push_back('\n'); output->append(errText); }
}
if (exitCode != nullptr) *exitCode = result.exitCode;
```
（客户端会把 `request.output` 截到 `outputByteLimit`，默认 256 KiB；`terminal/output|wait_for_exit|kill|release` 已全部实现并经 6 轮单测。）

### P2（实时 trustPolicy）：切工作区后重启 Agent 不得沿用旧策略

`src/ui/MainWindow.hpp` 私有成员（靠近 `agentPanel_`）加：
```cpp
std::shared_ptr<npide::ToolchainTrustPolicy> acpTrustPolicy_;
```
`src/ui/MainWindowAcpWiring.cpp` 用**每次调用重建**替换当前一次性 `auto trustPolicy = std::make_shared<...>`（现 ~L208-215）：
```cpp
host.trustPolicy = [this]() -> void* {
    acpTrustPolicy_ = std::make_shared<npide::ToolchainTrustPolicy>(
        npide::ToolchainTrustPolicy::buildContext(
            services_->paths, {npide::path::PathToUtf8(workspaceRoot_)}));
    return static_cast<void*>(acpTrustPolicy_.get());
};
```
（`AcpClientOptions.trustPolicy` 只在 `start()` 同步使用，shared_ptr 覆盖即可保证生命周期。）

### P3（RAC-75 线程安全）：`host.readTextFile`/`applyWrite` 不得在 ACP 线程直接遍历 UI `tabs_`

ACP 的 `fs/read_text_file` 在接收线程、`fs/write_text_file` 在反向 worker 线程调用 host；当前 lambda 直接遍历 UI 拥有的 `tabs_`（39 §0.2 ③ 的数据竞争）。建议 marshal 到 UI 线程（AgentPanel 的 prompt 在独立 `promptThread`，UI 消息循环不被阻塞，故可安全等待）：
```cpp
host.readTextFile = [this](const std::string& path,
                           std::string* error) -> std::optional<std::string> {
    auto result = std::make_shared<std::optional<std::string>>();
    auto errorOut = std::make_shared<std::string>();
    std::promise<void> done;                       // 或 condition_variable
    std::future<void> finished = done.get_future();
    queueUiTask([this, path, result, errorOut, &done]() {   // 注意：不可捕获栈引用跨超时
        *result = ReadLiveBufferOnUiThread(path, errorOut.get());   // 原 tabs_ 遍历体抽成私有方法
        done.set_value();
    });
    if (finished.wait_for(std::chrono::seconds(30)) != std::future_status::ready) {
        if (error != nullptr) *error = "UI 线程忙，无法读取实时缓冲";
        return std::nullopt;
    }
    if (error != nullptr) *error = *errorOut;
    return *result;
};
```
- 注意：`done` 不能按引用被 UI 任务长期持有——建议改为 `std::shared_ptr<std::promise<void>>` 捕获；`host.applyWrite` 同理（权限卡由 AgentPanel 的 `RequestWritePermission` 展示，若其内部非 UI 线程，也需先 `queueUiTask` 再显示 ModalCard）。
- 也可接受折中：由 lead 决定在 wiring 加 `std::mutex tabsMutex_` 并对 tabs_ 所有写点加锁（改动面更大，不推荐）。

### P4（通知 agent-panel 的 API 变更，已在本工作包生效）

- `AcpClientCallbacks::createTerminal` 参数改为 `AcpTerminalRequest&`（非 const）；新字段 `terminalId/outputByteLimit/output/exitCode/exited/timedOut`。
- 新可选回调 `AcpClientCallbacks::killTerminal`。
- `AcpClientOptions.permissionMode`（`"ask"`/`"readOnly"`/`"allow"`）已生效；`readOnly` 时客户端直接拒绝 write/terminal。
- `AcpClient::crashCount()` 可驱动 UI 熔断提示（kAcpCrashCircuitThreshold/WindowMs 已在 `start()` 生效）。
- `AcpDiscovery::DiscoverAcpAgents(baseDir, workspaceRoot, settings.acp, includeEnvironment=settings.acp.autoDiscover)`；`AcpAgentProfile.trustLevel/needsApproval` 可直接用于 L3 徽标与审批。

---

## 7. 改动文件清单（我的写作用域）

- 新增：`src/acp/AcpDiscovery.cpp`、`src/platform/BatchShimResolver.{hpp,cpp}`、`tests/unit/acp_discovery_test.cpp`
- 修改：`src/acp/AcpClient.{hpp,cpp}`、`src/acp/AcpProtocol.{hpp,cpp}`、`src/acp/AcpServer.cpp`、`src/acp/AcpWorkspace.cpp`、`src/app/App.cpp`、`src/security/ToolchainTrustPolicy.{hpp,cpp}`、`src/intelligence/LspManager.cpp`（仅垫片段）、`tests/mock/mock_acp_agent.cpp`、`tests/unit/acp_{client,protocol,server}_test.cpp`
- 未触碰：`MainWindow*.{hpp,cpp}`、`AgentPanel.*`、`CMakeLists.txt`、`cmake/`、其他 `src/intelligence/*`、`LspPanel`、`ToolchainDialog/SettingsTab`。

校验辅助脚本（仅 build 目录，不入仓）：`build/acp/_r10_acp_server_e2e.py`、`build/acp/_r10_edit_shim.py`。
