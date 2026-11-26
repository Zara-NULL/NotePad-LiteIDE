# 十一次审查整改 — agent-acp 工作包报告（T0.1 / T0.2 / T0.3 / T2.3）

- 工作包：agent-acp（共享任务 `task-52`）
- 仓库：`D:\DSh workspace\NotePad-LiteIDE`，HEAD = `3314903`（v1.4.1），未 commit / 未 checkout / 未改版本号
- 构建：`build/acp`，Visual Studio 18 2026，Debug，`--parallel 2`，一次一个 target
- 依据：43 §0.1/§0.2/§2.1/§2.2、44 §1.1/§1.2/§1.3、45 T0.1/T0.2/T0.3/T2.3、46 BR-93/94/95/99、SR-27、RAC-84/85/86/89
- 报告时间：2026-11-26

---

## 1. 缺陷真实存在性核实（HEAD=v1.4.1，修前文件:行号证据）

逐条对照漏洞报告单，均在源码中复核为真，无一「不符」：

| 编号 | 缺陷 | 修前证据（HEAD 行号） | 核实结论 |
|---|---|---|---|
| AGENT-R11-01 | 测高遗漏 `SetWordWrapping` 致多行恒为 1 行 | `FontManager.cpp:257` `format->SetWordWrapping(NO_WRAP)`；`FontManager.cpp:399-412` `measureHeight()` 建 layout 后无 `layout->SetWordWrapping`；`D2DContext.cpp:504-522` `measureText()` 同样缺失；`AgentPanel.cpp:1430-1439` 用 `measureHeight(..., wrap=true)` 但高度公式无 4 DIP 底距；实绘 `AgentPanel.cpp:1874-1880` 用 `drawText(..., wrap=true, clip=true)` | ✅ 真实 |
| ACP-R11-01 | stderr/退出码失明 + 裸指针 UAF + 无 env | `AcpClient.cpp:156-162` stderr 只写日志（取前 512B）即丢弃；`AgentPanel.cpp:1153-1164` `FailLaunch` 用通用文案覆盖 onExit 退出码；`AgentPanel.cpp:1201-1203` + `MainWindowAcpWiring.cpp:255-260` 向 connectThread 传 `acpTrustPolicy_.get()` 裸指针；`Settings.hpp:114-120` `AcpProfileSettings` 无 `env`；`AcpClient.cpp:786-789` 空工作区英文硬错 | ✅ 真实 |
| AGENT-R11-02 | 徽章压字/L2 伪装/横滚错位/窄按钮/熔断失效 | `AgentPanel.cpp:1997-2011` 徽章 `right-112..right-82` 与 source `right-82` 直接重叠且前缀重复 `[Lx]`；`#L562` 硬编码 `"L2"`；`#L1517-1540` `PlaceCaret` 未加横向 `scroll`；`#L680` `permissionAsk` 46 DIP；`#L1231` 每次启动 new AcpClient 致客户端级熔断永不触发 | ✅ 真实 |
| ACP-R11-02 | maxSessionUpdates 未贯通 / 模型未留存 / 无 initialize 门禁 | `AcpClient.cpp:222` 只用常量 `kAcpMaxSessionUpdates`，忽略 `AcpSettings::maxSessionUpdates`；`AcpClient::newSession` 只解析 `sessionId`；`AcpServer.cpp:223-294` `HandleSessionPrompt/HandleWriteTextFile` 无 `initialized` 校验 | ✅ 真实 |

> 未修改禁改文件：`src/ui/MainWindow.cpp/.hpp`、ToolchainDialog/SettingsTab/QuickJump/EditorViewport/TextDocument/LspClient、CMake。

---

## 2. 交付内容

### T0.1（P0）DirectWrite 多行测高根因
- `src/ui/FontManager.cpp:417`：`measureHeight()` 创建 `IDWriteTextLayout` 后调用
  `layout->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP)`；
  `WRAP` 与 `D2DContext::drawText()` 使用**同一枚举**，长无空格路径（`...\dsh-acp-launcher.exe`）采用 DirectWrite 紧急折词，测高与实绘一致。
- `src/ui/D2DContext.cpp:519`：`measureText()` 同步补齐；同时补 `!dwrite_` 空指针守卫（避免未初始化直崩）。
- `src/ui/AgentPanel.cpp`：`Impl::MessageHeight()` 改走新 pure 函数 `AgentPanel::ComposeMessageHeight()`：
  `角色标签 16 + 上间距 6 + 实测折行文本高 + 底部内边距 4 DIP`；与 `drawText(message.text, fonts.ui(), ..., wrap=true, clip=true)` 使用同一 `fonts->ui()` / 同宽（`messages.width()-8`）。

### T0.2（P0）ACP 诊断 / 安全 / env
- `src/acp/AcpClient.hpp/.cpp`：
  - 新增线程安全有界 `stderrTail_`（`kStderrTailBytes = 2048`，经 `SanitizedLogger::sanitize`，截断不会切半个 UTF-8 前导字节）+ `lastExitCode_`；
  - 公开 `recentStderr()` / `lastExitCode()`（`std::optional<int>`）；
  - `SendRequest()` 在「进程未运行 / stdin 不可写」提前返回时拼入 `; exit code N; stderr: <首因>`（实测输出 `agent process exited before replying (exit code 1); stderr: Error: EPERM: ...`）；
  - `AcpClientOptions::trustPolicy` 升级为 `std::shared_ptr<const npide::ToolchainTrustPolicy>`，connectThread 捕获 options 时按值持有一份，析构/切换工作区后台不再悬空。
- `src/ui/AgentPanel.cpp`：
  - `FailLaunch()` 不再抹掉退出码：状态栏短摘要含 `（退出码 N）`，聊天区**单条系统消息**完整展示 `退出码 + stderr 首因`（≤400B，脱敏）；
  - 空工作区：在 `Launch()` 前置中文可操作引导（「文件 → 打开文件夹…」），不再落到客户端英文硬错；
  - 新 `AcpProfileSettings::env`（见下）经 `AcpClientOptions::environment` 注入。
- `src/ui/MainWindowAcpWiring.cpp`：`host.trustPolicy` 返回 `std::shared_ptr<const ToolchainTrustPolicy>`（删除裸 `get()`），`MainWindow.hpp` 的 `acpTrustPolicy_` 成员无需改类型（隐式转换 `shared_ptr<T>`→`shared_ptr<const T>`）。
- `src/core/Settings.hpp/.cpp`：`AcpProfileSettings::env`（`"KEY=VALUE"` 列表）+ 受控策略：
  - `IsForbiddenEnvKey()`：拒绝 PATH / PATHEXT / SystemRoot / SystemDrive / windir / COMSPEC / OS / USERPROFILE / HOMEDRIVE / HOMEPATH / APPDATA / LOCALAPPDATA / TEMP / TMP / PROGRAMDATA / PROGRAMFILES* / COMMONPROGRAMFILES* / ALLUSERSPROFILE / PUBLIC / NODE_OPTIONS / NODE_PATH / SHELL（大小写不敏感）；显式允许 `ELECTRON_RUN_AS_NODE=1`；
  - `SanitizeEnv()`：≤16 对、键 ≤64B（ASCII `[A-Za-z0-9_]`、首字符非数字）、值 ≤1024B、拒绝内嵌 NUL/换行、重复键后者覆盖；
  - 读写 config.json 均过 `SanitizeEnv`（手改配置也无法夹带系统变量）；
  - `AcpClient::start()` 再执行一次 `SanitizeEnv`（纵深防御），经 `ProcessOptions::environment` 覆盖在**继承的父环境**之上（`inheritParentEnvironment=true`，零 Shell）。
  - 面板 Launch 从「所选已存预设」或「program+args 匹配的预设」取 `env` 透传。

### T0.3（P0）AgentPanel 精修
- 下拉行：新增 pure `AgentPanel::ProfileRowColumns(row)` —— 主名列 `< badge.left-4`、`30 DIP` 徽章、source 列 `badge.right+4 .. row.right-6`，**三列严格不重叠**；去掉重复 `[Lx] ` 前缀。
- `AgentPanel::BuildProfileChoices(settings, discovered, const ToolchainTrustPolicy* policy = nullptr)`：`savedProfiles` 用真实 `policy->classify()` 定级；无策略时 `"L3"` 兜底（不再伪装 L2）；`RefreshChoices()` 在 UI 线程取 `host.trustPolicy()`（`shared_ptr` 保活）后传入。
- `PlaceCaret()`：新增 pure `FieldScrollOffset()`（与 `DrawField()` 同一公式）+ `CaretIndexForRunX()`；点击坐标先加回横向 `scroll` 再二分定位（长路径点击偏差 ≤1px，测试按 UTF-16 索引精确断言）。
- `layout.permissionAsk` 46→**64 DIP**（"逐次审批"不省略）；快速设置第二行新增「重置熔断」按钮（`layout.crashReset`）。
- 崩溃熔断上提：新增 `AgentCrashCircuit`（`AgentPanel::Impl` 成员，按 program 键、滑动窗口 120s、阈值 3），`onExit(exitCode!=0 && !cancelled)` 记录；`Launch()` 在熔断打开时拦截启动并给出中文说明；⚙ 内「重置熔断」= `ResetAll()`。

### T2.3（P1）ACP 协议
- `AcpClientOptions::maxSessionUpdates`（0 → `kAcpMaxSessionUpdates`）：面板从 `AcpSettings::maxSessionUpdates` 注入；`HandleNotification("session/update")` 按该上限真实截断，首个越界记一条协议错误。
- `newSession()` 保存 `session/new` 的 `agentInfo` / `configOptions`（原样 JSON dump，脱敏由调用方负责），新增 `agentInfoJson()` / `configOptionsJson()`；面板把 `agentInfo.name` 显示在已连接胶囊/状态栏。
- `AcpServer`：除 `initialize`/`authenticate` 外所有业务请求（`session/new`、`session/prompt`、`fs/read_text_file`、`fs/write_text_file`、`workspace/*`、`terminal/*`）未完成 initialize 时返回 JSON-RPC `kInvalidRequest`（"initialize must complete before <method>"）。

---

## 3. 共享契约签名变化（lead 需同步文档）

| 位置 | 变化 |
|---|---|
| `AcpClientOptions::trustPolicy` | `const npide::ToolchainTrustPolicy*` → `std::shared_ptr<const npide::ToolchainTrustPolicy>` |
| `AcpClientOptions` | 新增 `std::vector<std::pair<std::string,std::string>> environment`、`std::size_t maxSessionUpdates = 0` |
| `AcpClient` | 新增 `std::string recentStderr() const`、`std::optional<int> lastExitCode() const`、`std::string agentInfoJson() const`、`std::string configOptionsJson() const` |
| `AgentPanelHost::trustPolicy` | `std::function<void*()>` → `std::function<std::shared_ptr<const npide::ToolchainTrustPolicy>()>` |
| `AgentPanel::BuildProfileChoices` | 增加第三参 `const npide::ToolchainTrustPolicy* policy = nullptr`（兼容旧调用） |
| `AgentPanel` | 新增 `void showCaptureDemoMessages()`、`std::vector<AgentMessageModel> conversationMessages() const`、静态 `ComposeMessageHeight/FieldScrollOffset/CaretIndexForRunX/ProfileRowColumns`；新类型 `AgentCrashCircuit`/`AgentProfileRowColumns` |
| `AcpProfileSettings` | 新增 `std::vector<std::string> env` + `static IsForbiddenEnvKey/SanitizeEnv` + `kMaxAcpEnvEntries=16` |

`src/ui/MainWindow.hpp` 未改动（`acpTrustPolicy_` 仍是 `shared_ptr<ToolchainTrustPolicy>`，lambda 返回 `shared_ptr<const ...>` 由隐式转换完成）。

---

## 4. 测试与真实结果

新增/扩展测试（均在允许写域内）：
- `tests/ui/agent_panel_text_measure_test.cpp`（新）：真实 DirectWrite `FontManager::measureHeight` / `D2DContext::measureText` 折行断言、`ComposeMessageHeight` 4 DIP 底距、`ProfileRowColumns` 零重叠/徽章 30 DIP、`FieldScrollOffset`+`CaretIndexForRunX` 长路径点击 ≤1 字符、L3 真标、`AgentCrashCircuit` 3 次熔断+重置、`showCaptureDemoMessages()` 两条示例 + 高度断言。
- `tests/unit/acp_client_test.cpp`（扩展）：EPERM stderr + exit code 1 透出、`shared_ptr` 策略生命周期（reset 后仍可启动）、env 注入（`ELECTRON_RUN_AS_NODE=1`/父环境继承 `NPIDE_PARENT_MARKER`/`PATH` 覆盖被屏蔽）、`maxSessionUpdates=2` 截断、`agentInfo/configOptions` 留存。
- `tests/unit/acp_server_test.cpp`（扩展）：未 initialize 时 `session/new|session/prompt|fs/*|workspace/*` 全部 `kInvalidRequest` 且写盘未发生；`runAcpServerLoop` 用例补 initialize 帧。
- `tests/unit/acp_env_policy_test.cpp`（新）：系统变量黑名单、畸形/超长/NUL/重复项、16 条上限、config.json 规范化往返（PATH/SYSTEMROOT 落盘前后均被剔除，`ELECTRON_RUN_AS_NODE` 保留）。
- `tests/mock/mock_acp_agent.cpp`（扩展）：`exit-eprem`（stderr EPERM + 退出码 1）、`env-echo`、`stream-many`、`session/new` 返回 `agentInfo/configOptions`。
- 既有 UI 断言随行为更新：`tests/ui/ui_shortcut_map_agent_panel_test.cpp`、`tests/ui/agent_panel_quick_settings_test.cpp` 的 saved profile 期望由假 `L2` 改为无策略 `L3`。

### 真实 ctest 摘要（本次实际运行，非编造）

```
$ ctest --test-dir build/acp -C Debug -R "npide_test_acp|npide_mock_acp_agent" --output-on-failure
1/2 Test #11: npide_test_acp ...................   Passed    1.87 sec
2/2 Test #13: npide_mock_acp_agent .............   Passed    0.01 sec
100% tests passed, 0 tests failed out of 2

$ build/acp/tests/Debug/npide_test_acp.exe
All tests passed (657 assertions in 47 test cases)

$ build/acp/tests/Debug/npide_test_acp.exe "[v142]"
All tests passed (93 assertions in 9 test cases)

$ build/acp/tests/Debug/npide_test_ui.exe "[textmeasure],[caret],[profilecolumns],[trustbadge],[crashcircuit]"
All tests passed (96 assertions in 11 test cases)

$ build/acp/tests/Debug/npide_test_ui.exe "[capture]"
All tests passed (13 assertions in 1 test case)

$ build/acp/tests/Debug/npide_test_ui.exe "~[fieldmenu]"
test cases: 185 | 184 passed | 1 skipped
assertions: 7918 | 7918 passed
```

### 最终全量结果（待并行工作包 `toolchain-menu` T1.1 落地后复跑，已转绿）

首次全量运行时 `npide_test_ui` 有 4 个 `[fieldmenu]` 用例失败（`tests/ui/ui_build_preset_management_test.cpp` ↔ `ToolchainDialog`，属 `toolchain-menu` 并行 T1.1 的旧二进制，非本包文件）。`toolchain-menu` 修复并落盘后，我在 `build/acp` 重新编译并复跑：

```
$ cmake --build build/acp --config Debug --parallel 2 --target npide_test_ui
$ ctest --test-dir build/acp -C Debug -R "npide_test_acp|npide_test_ui" --output-on-failure
1/2 Test  #8: npide_test_ui ....................   Passed    7.95 sec
2/2 Test #11: npide_test_acp ...................   Passed    1.65 sec
100% tests passed, 0 tests failed out of 2
Total Test time (real) =   9.61 sec

$ build/acp/tests/Debug/npide_test_ui.exe
test cases:  191 |  190 passed | 1 skipped
assertions: 8128 | 8128 passed

$ build/acp/tests/Debug/npide_test_acp.exe
All tests passed (657 assertions in 47 test cases)
```

**结论：任务要求的两目标 `npide_test_acp` + `npide_test_ui` 真实 ctest 全绿（0 failed）。**

---

## 5. lead 接线点 / 后续动作
1. `--agent-demo-messages` CLI 开关：启动后调用 `agentPanel_->showCaptureDemoMessages()`（`AgentPanel.hpp` public，已落地；会先 `show()` 再注入 2 条 System 消息）。
2. 文档/SBOM 无需改版本号；签名变化见 §3。
3. 若 MainWindow 侧需要显示 `agentInfo` 模型菜单，可直接读 `AcpClient::agentInfoJson()/configOptionsJson()`；面板当前仅把 `agentInfo.name` 显示在胶囊。
4. `AcpServer` 行为变更：无 initialize 的 `--acp-server` 调用现在返回协议错误（外部脚本/回归需先 initialize；`tests/unit/acp_server_test.cpp` 已同步）。
5. 全量 `npide_test_ui` 已在 `toolchain-menu` T1.1 修复落地后复跑通过（191 cases / 8128 assertions，0 failed，见 §4）。

## 6. 风险与限制
- **未做 ASan 实跑**：`shared_ptr` 生命周期由单元测试（policy.reset 后仍可 start/initialize）+ 代码层按值捕获保证；`build/asan` 并发启动切换工作区压测未执行（CPU 约束 + 非本包构建目录），建议 acceptance 阶段补跑。
- **面板崩溃熔断的端到端路径**（连续真实崩溃 3 次）未做 GUI 级集成测试：`AgentCrashCircuit` pure 单测 + `onExit` 接线已覆盖；真实进程级 3 连崩需 HWND/模态确认，留给验收。
- `AcpClient` 客户端级 `crashTimes` 保留（既有 ACP-R10-03 测试仍绿），面板级熔断是新增的第二道，二者不冲突。
- `sanitize` 后 stderr 尾部以字节截断并跳过 UTF-8 续字节，极长单行仅展示首 400B。
- 首次全量 `npide_test_ui` 曾因他人并行 T1.1 旧二进制出现 4 个 `[fieldmenu]` 失败，`toolchain-menu` 修复后已复跑全绿（保留此记录以说明两次 ctest 结果的差异来源，非本包文件问题）。
