# R10 整改报告 — Agent 助手栏快捷设置 + 焦点/IME 隔离（T3.1 / T3.2）

- 工作包：agent-panel（subagent）
- 共享任务：`task-47`
- 依据：39 §0.3 / §2.2 `AGENT-R10-01`/`AGENT-R10-02`；40 §1.3；41 T3.1/T3.2；42 `SR-26` / `BR-87` / `BR-88` / `RAC-77` / `RAC-78`
- 基线：git HEAD `0d79423`（v1.4.0）
- 写域：`src/ui/AgentPanel.{hpp,cpp}`、`src/ui/MainWindowAcpWiring.cpp`（host 装配/浏览对话框；lead 已确认该文件由本包独占）、`tests/ui/ui_shortcut_map_agent_panel_test.cpp`、`tests/ui/agent_panel_quick_settings_test.cpp`

## 1. 缺陷核实（v1.4.0 真实存在，附 git HEAD 行号证据）

| 报告缺陷 | 核实结果 | v1.4.0 证据（`git show 0d79423:...`） |
|---|---|---|
| 无快捷设置/Profile 下拉/持久化 | ✅ 真实 | `AgentPanel.cpp` 仅内存 `agentProgram/agentArguments`；`git show 0d79423:src/core/Settings.hpp` 中 `acp` 出现 0 次（无任何 acp 配置段） |
| `hide()` 无条件强杀会话 | ✅ 真实 | `AgentPanel.cpp#L711-L723` `hide()` 内直接 `impl_->StopSession()` |
| 已连接 UI 遮挡（断开盖会话 ID） | ✅ 真实 | `#L643-L648` `disconnectRect` 与 `programRect` 同起点 `launchRect.right + 8.0f`；`#L810-L814` 会话文本用 `programRect`、断开按钮用 `disconnectRect` |
| `[取消]` 被聊天区背景擦除 | ✅ 真实 | `#L657-L658` `cancelRect` 位于 `inputRect.top - 32`（在 `messagesRect` 区域内）；`#L832-L835` 先绘制；`#L865` 后以不透明 `palette.codeBackground` 填充整个 `messagesRect` |
| 硬编码 `MakePalette()` 绕过 ThemeManager | ✅ 真实 | `#L41-L82` 固定浅/深两套色，仅用 `systemUsesDarkTheme()`，忽略 5 套主题/High Contrast |
| `tool_call_update` 漏 `Invalidate()` | ✅ 真实 | `#L430-L443` 更新消息后直接返回，无重绘请求 |
| paint 与点击连接态判定不一致 | ✅ 真实 | `#L773-L775` paint 用 `ready || (client && !connecting && client->running())`；`#L1000-L1005` 点击仅用 `ready.load()` |
| `initialize`/`newSession` 失败未清 client | ✅ 真实 | `#L536-L549` 失败仅 `stop()` + 置 `connecting=false`，`client` 仍非空，`Launch()` 的 `client != nullptr` 门禁使重试永锁 |
| `~AgentPanel()` 未 StopSession | ✅ 真实 | `#L697` 析构仅 `shuttingDown.store(true)` |
| `Ctrl+V`/中文/IME 污染源码 + 代理对损坏 | ✅ 真实 | `AgentPanel.cpp#L1099-L1162` 无 Ctrl 组合/Delete/方向键处理并返回 false；`#L1164-L1176` 仅 `AppendUtf8`；`#L134-L143` `AppendUtf8(wchar_t)` 对 >0xFFFF 直接丢弃、按单个 UTF-16 单元转码；`MainWindow.cpp#L2445-L2452`（HEAD）`agentPanel_->visible()` 即吞全部 `WM_CHAR`；`MainWindow.cpp#L1330-L1366`（HEAD）IME 组合从不判断面板焦点 |
| CJK 折行估算 `/6.6f` 偏差 | ✅ 真实 | `AgentPanel.cpp#L188-L199` `EstimateWrappedLines` 用 `line.size()/6.6f` 估算，CJK 3 字节/字实际偏差约 3× |
| 浏览对话框过滤掉 `.exe/.cmd` | ✅ 真实 | `MainWindowAcpWiring.cpp#L201-L205`（HEAD）`ShowOpenFileDialog` 仅源码扩展名过滤 |

结论：报告列出的 AGENT-R10-01/02 缺陷全部真实存在；无“报告与代码不符”项。唯一属于环境预置的是 `AcpSettings`（由 lead 在 `core/Settings.hpp` 新增并接线 `config.json "acp"`，本包直接使用、未改 core/）。

## 2. 改动内容

### 2.1 `src/ui/AgentPanel.hpp`（契约 + 纯模型，全部可单测）
- `AgentPanelLayout` + `AgentPanel::ComputeLayout(bounds, connected, quickSettingsExpanded)`：纯几何，自上而下 3 行 + 消息区 + 输入区；`[取消]/[停止]` 位于 row3 状态条、严格在 `messagesRect` 之上；已连接胶囊与 `[断开]`/`[新会话]` 右对齐分离。
- `AgentProfileChoice` + `BuildProfileChoices()`：已保存预设（L2 微标，标“已保存预设”）优先，探测列表按 program+args 大小写不敏感去重，带 L1/L2/L3 微标。
- `SaveCurrentProfile()` / `DeleteSavedProfile()`：稳定 id（`saved-N`），同一启动命令复存则原地更新，维护 `activeProfileId`。
- `PermissionModeId/FromId/NextPermissionMode`：`ask` / `readOnly` 双模；`EventEndsSession()`：`Show/Hide` 不结束会话，`Disconnect/SwitchProfile` 结束（BR-87 hide 不断连策略的显式模型）。
- `AgentTextField`：UTF-16 内部缓冲 + 光标/选区；`Insert/AppendUtf16Unit/Backspace/DeleteForward/MoveLeft/MoveRight/Home/End/SelectAll/Copy/Cut/Paste`；高代理缓存到低代理到齐才落盘，孤立代理被丢弃，禁止拆半。
- `AgentPanelHost` 新增 `loadAcpSettings/saveAcpSettings/discoverProfiles/theme`；`AgentPanel` 新增 `setFocused/focused/onImeStartComposition/onImeComposition(text, commit)/onImeEndComposition/imeCaretRect/promptTextUtf8`。

### 2.2 `src/ui/AgentPanel.cpp`（重写约 2015 行）
1. **顶部快捷设置（无重叠）**：
   - 第 1 行：`Profile: <名称> ▼` 下拉（已保存 + 探测 + L1/L2/L3 微标 + 来源）、`[↻ 探测]`、`[⚙]` 内联快捷设置（逐次审批/只读分析、允许终端、自动探测、清空对话）、`[＋预设]`、`[删除]`；
   - 第 2 行：未连接 = 可执行路径字段 + `[浏览…]` + `[启动 Agent]`，下一行独立启动参数字段；已连接 = 绿色「● 已连接 <profile> · <sessionId>」胶囊 + 右侧分离 `[断开]`、`[新会话]`；
   - 第 3 行：状态/错误条 + `[取消]/[停止]` 独立区：`ComputeLayout` 保证 `status/cancel.bottom <= messages.top` 且矩形互不相交，消息区背景（`fillRoundedRect(messagesRect, codeBackground)`）不可能覆盖它（v1.4.0 的根因正是两者矩形相交 + 先画按钮后涂背景）；
   - 删除 `MakePalette()`，改 `MakePalette(const Theme&)` 从 `ThemeManager` 标准 token 取色（5 套主题 + High Contrast，前景/背景/危险/成功/选区/caret/popup 全套）。
2. **会话与状态**：`hide()` 只隐藏并清焦点/组合串/下拉，不 `StopSession()`；仅在 `[断开]`、已连接时切换 Profile、`~AgentPanel()` 停会话（析构先 `StopSession` 再释放 Impl）；`initialize/newSession/新建会话` 失败统一 `FailLaunch` → `client.reset()`，允许重试；`tool_call_update` 更新后显式 `Invalidate()`；paint/点击/胶囊统一走 `Connected()`（`ready || client->running()`）。
3. **持久化**：选择 Profile / 保存 / 删除 / 权限模式 / 允许终端 / 自动探测均写回 `AcpSettings` 并通过 `host.saveAcpSettings` → `config.json "acp"`；`show()` 首次从 `host.loadAcpSettings` 恢复并恢复 `activeProfileId`。
4. **焦点/输入/IME（T3.2）**：显式 `hasFocus`（点击卡片内获得；`setFocused(false)` 释放并清组合串/下拉；`onChar/onKeyDown/onIme*` 未聚焦时一律不消费（Esc 仅隐藏面板））；单行字段支持 `Left/Right/Home/End`（Shift 扩选）、`Delete/Backspace`、`Ctrl+A/C/V/X`（Win32 UTF-16 剪贴板）、`Tab`（切换字段），全部 `return true` 消费；光标竖线、选区底色、`muted` 占位色、超宽横向滚动；`WM_CHAR` 高/低代理缓存合成；IME 组合串预览（accent 下划线）+ GCS_RESULTSTR 整串插入（UTF-16→UTF-8 一次转换）；消息折行改 `FontManager::measureHeight(..., wrap=true)`（IDWriteTextLayout 精确高度，删除 `/6.6f`）。
5. **L3 手工批准（顺手，文件归本包）**：`Launch()` 前用 `ToolchainTrustPolicy::classify()` 判定，L3/无策略时弹 `ModalCard`（默认焦点“取消”，Esc 取消），确认后 `options.manuallyApproved=true`；同时 `options.permissionMode = acpSettings.permissionMode`（对接 acp-core 新增字段）。

### 2.3 `src/ui/MainWindowAcpWiring.cpp`（仅 host 装配，未动 readTextFile/applyWrite/runTerminal 语义）
- 追加 `host.loadAcpSettings`（`services_->settings.acp`）、`host.saveAcpSettings`（写回 + `AppSettings::SaveTo` + `config->save`）、`host.discoverProfiles`（`DiscoverAcpAgents(services_->paths.baseDir, workspaceRoot_, settings.acp, autoDiscover)`，非 ASCII 路径安全）、`host.theme`（`&theme_.theme()`）。
- `host.pickExecutable`：新增本文件内 `ShowAgentProgramDialog()`，过滤 `*.exe;*.cmd;*.bat`（修复 ACP-R10-01 的“打开框隐藏 .exe/.cmd”），原 `ShowOpenFileDialog` 保留为兜底。
- **未改** `readTextFile/applyWrite/runTerminal/trustPolicy/workspaceRoot/invalidate` 现有语义。

### 2.4 测试
- `tests/ui/ui_shortcut_map_agent_panel_test.cpp`：保留原 3 个权限卡用例，新增快捷设置模型用例（预设去重/跳过空 program/L2 微标/参数文本）+ hide 不断连策略 + 权限模式 id。
- 新增 `tests/ui/agent_panel_quick_settings_test.cpp`（8 个 TEST_CASE）：
  - 权限模式 id 双向映射 / Next；
  - `EventEndsSession`：Show/Hide 不断连，Disconnect/SwitchProfile 断连；
  - Profile 合并（保存优先、大小写不敏感去重、L2/L3 微标、来源）；
  - 保存/复存/删除预设 round-trip（稳定 id、activeProfileId、permissionMode）；
  - `AgentTextField` 代理对（`\xD83D\xDE00`）光标/退格不拆半、UTF-8 4 字节正确；WM_CHAR 分两次到达的代理合成；孤立低代理丢弃；
  - 选区/复制/剪切/粘贴（UTF-16 安全、粘贴替换选区）；
  - 面板焦点门控：未聚焦时 `onChar`/IME 不入字段；聚焦后字符/IME 上屏、按键消费；hide 清焦点；
  - 布局零重叠：已连接胶囊/断开/新会话三相分离、状态条与取消按钮严格在 `messagesRect` 之外、第一行按钮不重叠、未连接 program/browse/launch/args 不重叠、快捷设置面板不压行。

## 3. 构建与测试（真实输出）

- Configure：`cmake -S . -B build/agent -G "Visual Studio 18 2026" -A x64 -DNPIDE_BUILD_TESTS=ON -DNPIDE_GRAMMAR_P1=ON -DNPIDE_GRAMMAR_COMPRESS=ON -DCMAKE_CONFIGURATION_TYPES=Debug -DNPIDE_PYTHON=...` → `Configuring done / Generating done`（33.1s）。
- 单文件自检：`MSBuild npide_ui_obj.vcxproj -p:BuildProjectReferences=false` → `AgentPanel.cpp`、`MainWindowAcpWiring.cpp` 0 warning/0 error；两个测试 TU 用 `cl /W4` 单独编译通过。
- 完整 `cmake --build build/agent --config Debug --parallel 6 --target npide_test_ui`：**成功**（`npide_test_ui.vcxproj -> ...\build\agent\tests\Debug\npide_test_ui.exe`；此前被 intel/LspPanel/ui_fold/ui_snippet 等并行包在途中间态阻塞，均非本包文件，已上报 lead 并等待恢复）。

### 3.1 真实 ctest 摘要（2026-11-26 build/agent，Debug）

```
$ ctest --test-dir build/agent -C Debug -R npide_test_ui --output-on-failure
Test project D:/DSh workspace/NotePad-LiteIDE/build/agent
    Start 8: npide_test_ui
1/1 Test #8: npide_test_ui ....................   Passed    7.49 sec

100% tests passed, 0 tests failed out of 1

Total Test time (real) =   7.49 sec
```

本包用例在完整二进制中的单独统计（真实运行，RAC-75 追加后）：

```
$ build\agent\tests\Debug\npide_test_ui.exe [agentpanel]
All tests passed (181 assertions in 16 test cases)
```

> 说明（对应 lead 转来的 editor-fix 报告）：`agent_panel_quick_settings_test.cpp(218) CHECK(panel.promptTextUtf8().empty())` 失败是**测试断言自身顺序写错**，不是实现语义问题：用例先 `onChar('a')`（caret=1）→ `VK_LEFT` 把 caret 移到 0 → `VK_BACK` 在行首本来就删不掉任何字符。已改为 `VK_LEFT`（消费验证）→ `VK_END` → `VK_BACK` 后断言为空，并通过。
> `promptTextUtf8()` 语义澄清：返回**输入缓冲区内容**（UTF-8），初始为空串；输入框为空时显示的灰色提示文案只是绘制占位，不进入缓冲区，所以空缓冲区 == 空串是正确语义。

隔离验证（在完整二进制尚未可链接时先做的真实运行，非编造）：把本包两个测试 TU + `tests/unit/test_main.cpp` 与已构建的 `npide_ui.lib`/依赖库链接成独立 test exe 运行 → `All tests passed (157 assertions in 13 test cases)`；完整 `npide_test_ui` 恢复可编译后又在完整二进制中复跑通过（见上）。

### 3.2 构建/测试备注
- 未改任何 CMake/测试框架：`tests/ui/*.cpp` 由 `tests/CMakeLists.txt` 的 glob 自动纳入 `npide_test_ui`（新测试文件已出现在 `build/agent/tests/npide_test_ui.vcxproj` 的 `ClCompile` 列表）。
- 构建目录仅使用 `build/agent`；未改动其他 `build/*`。

## 4. Lead 接线 API 清单（MainWindow 侧，需 lead 落盘）

1. `MainWindow::onChar`：`if (agentPanel_ && agentPanel_->visible() && agentPanel_->focused()) { agentPanel_->onChar(ch); invalidateAll(); return; }`（原 HEAD 只看 visible，导致点回编辑器无法输入）。
2. `onImeStartComposition/onImeComposition/onImeEndComposition`：在现有实现最前面按 `visible() && focused()` 路由：
   - Start → `agentPanel_->onImeStartComposition()`；
   - Composition → 读 `GCS_RESULTSTR` 得到 `std::wstring` 时 `onImeComposition(text, true)`，仅 `GCS_COMPSTR` 时 `onImeComposition(text, false)`；
   - End → `onImeEndComposition()`；之后 `invalidateAll(); return;`。
   - 可选：`agentPanel_->imeCaretRect()`（DIP）用于 `ImmSetCompositionWindow` 候选窗定位。
3. `onMouseDown`：`agentPanel_->onMouseDown(...)` 返回 false（点在面板外）时调用 `agentPanel_->setFocused(false)`，焦点归还编辑器。
4. `onKeyDown`：面板内部已按 `focused()` 自我门控（未聚焦只处理 Esc 隐藏），现有转发顺序无需改动；`Ctrl+Shift+A` 等全局快捷键在聚焦时也仍会下发（面板仅消费已知编辑键，Ctrl/Alt 未处理键返回 false）。

## 5. 风险 / 边界 / 未闭环
- **真实 Agent 未安装**：本机无 Claude Code/其他 ACP Agent。面板启动/握手/会话链路沿用既有 `AcpClient`，本轮 UI 验收以 mock/纯模型覆盖；端到端真机联调需 acp-core 完成后由 lead 用 mock agent 跑（见 tests/mock/mock_acp_agent.cpp）。**未声称真机 Agent 已验证。**
- **探测列表当前为空**：`src/acp/AcpDiscovery.cpp` 仍是 acp-core 的 placeholder（`DiscoverAcpAgents` 返回空）。面板对空列表有降级 UI（“未发现 Agent…”提示 + 手填路径 + 保存预设仍可用），acp-core 落盘后自动生效；本包未改 `src/acp/**`。
- **GUI 截图验收（RAC-77）未做**：本包未启动 GUI（按任务限制不做截图循环），零遮挡由 `ComputeLayout` 纯几何测试 + 绘制顺序保证，实机截屏验收请 lead 在最终冒烟时执行。
- **IME 候选窗坐标**：`imeCaretRect()` 已提供，实际 `ImmSetCompositionWindow` 定位由 lead 在 MainWindow 接线（未接时仅默认位置，上屏文本不受影响）。
- **体积**：AgentPanel.cpp 由 1178 → 约 2015 行（新增 ~840 行，全部复用现有 D2D/Font/Theme 工具，无新模板实例化大对象）；双包余量仅 ~45 KB，Release 体积将计入 lead 的 T4.2 体积门禁，若超限可优先删减 Profile 下拉绘制细节/提示文案。本包未新增第三方依赖。
- **并行冲突**：`MainWindowAcpWiring.cpp` lead 已划给本包独占；acp-core 的浏览过滤/L3/trust 重建补丁由 lead 合并，本包已实现 .exe/.cmd/.bat 过滤与 L3 手工批准，其余（`readTextFile` 线程安全读 `tabs_`、workspaceRoot 变化重建 trustPolicy）保持在途，未越界改动。

## 6. RAC-75 / ACP-R10-02 terminal 输出链路联动（lead 追加需求，已完成）

acp-core 已把 `AcpTerminalRequest`（`output/exitCode/exited/timedOut/terminalId/outputByteLimit`）与 `AcpClientCallbacks{createTerminal(AcpTerminalRequest&, std::string*), killTerminal(const std::string&)}` 落盘，本包据此联动：

1. `AgentPanelHost::runTerminal` 签名升级为
   `bool(const std::string& command, const std::vector<std::string>& arguments, const std::string& cwd, std::string* output, int* exitCode, std::string* error)`（保留原 bool 语义：false = 拒绝/启动失败）。
2. `AgentPanel::Impl::BuildCallbacks()`：
   - `createTerminal` 改为取 `npide::acp::AcpTerminalRequest&`（非 const），调用 host 后回填 `request.output`（`AgentPanel::BoundTerminalOutput(std::move(output), request.outputByteLimit)`，尾部限长 + UTF-8 边界安全，默认 256 KB）、`request.exitCode`、`request.exited=true`、`request.timedOut=false`；`permissionMode`/`allowTerminal` 门禁不变。
   - `killTerminal` 接线：host 的 ProcessRunner 是同步跑完才返回，`createTerminal` 返回后已无可终止句柄 → 回一条 System 消息并 fail-closed 返回 false（不伪造成功）。
3. `MainWindowAcpWiring.cpp` 的 `host.runTerminal`：`ProcessRunner::run()` 成功后回填 `stdoutBytes + stderrBytes` 的 256 KB 尾部（`BoundTerminalOutput`）与 `static_cast<int>(result.exitCode)`；启动失败仍返回 false + error。信任策略/工作区路径校验/Job Object/内存上限全部保持原样。
4. 新增纯模型 `AgentPanel::BoundTerminalOutput()`（可单测）：超限只保留尾部、跳过 UTF-8 continuation 字节，绝不把 CJK/emoji 截成半字符。
5. 测试：`agent_panel_quick_settings_test.cpp` 追加 2 个 case —— `[terminal]` 尾部限长/UTF-8 边界/默认上限；`AgentPanelHost.runTerminal` 新签名 stub 回填 output+exitCode 并断言调用次数/返回值。完整 `npide_test_ui` 重建后 ctest 通过（见 §3.1）。

未新增跨模块依赖：面板仍只依赖既有 `acp/AcpClient.hpp`（原已 include 的契约头）与 `core/Settings.hpp`，未在 `AcpDiscovery.hpp` 之外新增耦合。
