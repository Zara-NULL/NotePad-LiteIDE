# 十二次审查 agent-ux 工作包报告（v1.4.3 / T0.1 + T1.2 AgentPanel）

- 任务：共享任务 `task-56`（Owner: agent-ux）
- 仓库：`D:\DSh workspace\NotePad-LiteIDE`，基线 HEAD=`b9ff9a3`（v1.4.2），工作树保留 lead 预置改动（Settings `externalAgentApi`、CMake 1.4.3、scripts 清理）
- 依据：47 §2.1/§2.2、48 §1.1/§2.2、49 T0.1/T1.2、50 SR-30/BR-105/RAC-93/RAC-96
- 写作用域：`src/ui/AgentPanel.{hpp,cpp}`、`tests/ui/agent_panel_r12_test.cpp`（新增）、`tests/ui/ui_shortcut_map_agent_panel_test.cpp`（未改动）
- 禁止项遵守情况：未改 MainWindow.* / ToolchainDialog / SettingsTab / LiveAgentBridge / src/acp / core/Settings.cpp / CMakeLists / 版本号；未 git commit/checkout/reset；未启动 GUI。

## 1. 缺陷基线核实（HEAD=b9ff9a3，真实 file:line 证据）

### 1.1 AGENT-R12-01（P1）旧档案 `env` 跨程序泄漏 —— 确认存在

- `src/ui/AgentPanel.cpp:1448-1461`（HEAD）：`Launch()` 只做 `selectedProfile >= 0 && < choices.size()` 的**单因子**判断，
  随后 `profileEnv = choices[selectedProfile].env;` 无条件继承，**没有** `npide::path::EqualI(choices[...].program, program)`；
  仅当 `profileEnv.empty()` 才按 `(program, argumentsText)` 匹配 `savedProfiles`。→ 选过带 `ELECTRON_RUN_AS_NODE=1` 的 Profile A 后
  手改/浏览成 B，A 的 env 会静默注入 B。
- 改写 `programField` 的路径**均未**清 `selectedProfile`（HEAD）：
  - `2709-2718` `onChar()`：`field.AppendUtf16Unit(character);` 无重置；
  - `2637-2643` `onKeyDown()` `Ctrl+V`：`field.Paste(clipboard)` 无重置；
  - `1900-1917` `onImeComposition(commit=true)`：`field.Insert(text)` 无重置；
  - `2498-2504` `onMouseDown()` `浏览…`：`impl.programField.SetText(...)` 无重置；
  - `1652-1677` `SelectProfile()`：下拉切换直接 `selectedProfile = index`（无 program 一致性校验）；
  - `Ctrl+X` / `Backspace` / `Delete` 修改 `programField` 同样不重置。
- 旧 `RefreshChoices()`（`1041-1044`）只在本字段为空时回填 program，但 `RefreshProfiles()` 会按 `activeProfileId`
  重新选中索引 → 出现「selectedProfile=A 但 programField=B」的陈旧组合（本包新增了针对该路径的端到端用例）。

### 1.2 AGENT-R12-02（P2）FailLaunch 双倍诊断 + PlaceCaret 失焦首击横滚 —— 确认存在

- `AcpClient.cpp:208-220` `ExitDiagnostics()` 已把 `" (exit code N); stderr: <首因>"` 追加进 `error`；
  HEAD `AgentPanel.cpp:1357-1373` `FailLaunch()` 又无条件 `diagnosis += ExitDiagnosticSuffix(failed)`
  （`ExitDiagnosticSuffix` 追加中文「（退出码 N）\nstderr 首因: ...」），状态栏再拼一次「（退出码 N）」→ 退出码/stderr 首因各出现 2 次。
- `onMouseDown()`（HEAD `2411`）先 `impl.hasFocus = true;`，之后才在 `2506-2517/2528-2532` 调 `PlaceCaret()`；
  HEAD `PlaceCaret()`（`1806-1829`）内部用 `focused = hasFocus && ...` 计算 scroll → 首次点击失焦长路径框时错误叠加
  `FieldScrollOffset()`，而 `DrawField()`（`1758-1761`）在未聚焦时按 `scroll = 0` 绘制 → 光标与视觉错位。

## 2. 修改内容

### 2.1 T0.1 / SR-30 / RAC-93（P1）`env` 档案隔离

`src/ui/AgentPanel.cpp` / `.hpp`：

1. **纯函数双因子解析**（可单测）：新增
   `AgentPanel::ResolveLaunchEnvironment(selectedProfile, choices, program, argumentsText, savedProfiles)`
   → `AgentLaunchEnvironment{ matchedProfile, variables }`。
   - 仅当 `0 <= selectedProfile < choices.size()` **且** `npide::path::EqualI(choices[selectedProfile].program, program)` 时
     才采用 `choices[selectedProfile].env`，否则 `matchedProfile = -1`；
   - 回退仅按 `(program, argumentsText)` 精确匹配 `savedProfiles`（`EqualI(program)` + `JoinArguments(arguments)==argumentsText`），
     绝不做 name/id 单键匹配；
   - 输出经 `AcpProfileSettings::SanitizeEnv()` 后成为 `KEY/VALUE` 对，`Launch()` 直接
     `options.environment = std::move(inherited.variables)`（与 `AcpClientOptions::environment` 字段同构）。
2. `Launch()` 改用上述解析，并把 `selectedProfile` 覆写为 `matchedProfile`（陈旧索引在后续 L3 审批/状态逻辑中同样不再生效）。
3. **任何改写 `programField` 的路径即时 `selectedProfile = -1`**：
   - `onChar()`（键入）、`onImeComposition(commit)`（IME 提交）、`onKeyDown` `Ctrl+V`（新增共用 `PasteIntoFocusedField()`）、
     `Ctrl+X`、`Backspace`、`Delete`（均以「文本确实改变」为条件调用 `InvalidateSelectedProfileIfProgramEdited()`）；
   - `浏览…` 选择（`programField.SetText` 后立即清零）；
   - 预设下拉 `SelectProfile()`：先置 `-1`，只有 `choice.saved`（持久化档案）才恢复索引；本机发现路径（saved=false）保持 `-1`，
     永远不会继承任何 env。
4. 新增证据钩子 `AgentPanelHost::launchOptionsObserver`（默认空，生产不影响启动）：在 `AcpClient::start()` 前于 UI 线程回调
   **最终** `AcpClientOptions`，测试据此断言真实传入的 `environment`。

### 2.2 T1.2 / BR-105 / RAC-96（P2）FailLaunch 去重 + PlaceCaret 首击横滚

1. **FailLaunch 去重**：新增纯函数
   `FailureTextHasExitCode()`（检测 `"exit code "`/`"退出码"`）、`FailureTextHasStderrCause()`（`"stderr:"`/`"stderr 首因"`）、
   `ComposeFailureDiagnosis(error, exitCode, stderrTail)`、`ComposeFailureStatus(what, error, exitCode)`。
   `FailLaunch()` 统一走这两个函数：`error` 已含退出码/`stderr` 标记时**不再追加**，否则最多追加一次中文退出码与首因。
   聊天系统消息与状态栏各自只出现 1 次退出码 / `stderr` 首因（原 `ExitDiagnosticSuffix` 已删除）。
2. **PlaceCaret 首击横滚**：`onMouseDown()` 在置 `hasFocus = true` / `focusedField` **之前**记录
   `const bool wasFocusedBeforeClick = impl.hasFocus;`，三个字段点击分支以 `wasFocusedBeforeClick && focusedField == N`
   计算 `fieldWasFocused` 并传入 `PlaceCaret()`；新增纯函数 `ClickCaretScroll(fieldWasFocused, caretX, areaWidth)`
   → 点击前未聚焦返回 `0.0f`（与 `DrawField()` 未聚焦 scroll=0 的绘制一致），点击前已聚焦才叠加 `FieldScrollOffset()`。
   两个证据访问器：`lastCaretClickWasFocusedForTest()`（记录 onMouseDown 捕获的点击前状态）。

### 2.3 新增测试（`tests/ui/agent_panel_r12_test.cpp`，glob 自动纳入 `npide_test_ui`）

- `stale selectedProfile env is never inherited by another program`（纯函数：命中/大小写不敏感/陈旧索引=0 变量/越界/
  无选择精确命中/参数不同不命中/name-id 不匹配）
- `browse to another executable drops the old profile env at launch`（端到端 RAC-93：真实点击 浏览→启动，
  断言 `AcpClientOptions::environment` 中 A 变量数 = 0）
- `an exact saved launch-command match still injects its env`（精确匹配 savedProfile 时 env 仍注入）
- `Launch re-validates a stale index restored by profile discovery`（探测按钮重建 choices 后陈旧索引被 Launch 清零）
- `every executable-path edit invalidates the selected profile`（键入 / IME 提交 / Ctrl+V 粘贴路径 / 浏览 / Backspace）
- `a discovered local-path drop-down row never keeps a profile selection`（下拉切到本机路径 → -1）
- `FailLaunch diagnosis never repeats the exit code or stderr cause`（RAC-96：各标记仅 1 次）
- `first click on an unfocused long path lands at scroll 0`（±1px：scroll=0 映射 + 已聚焦仍走 scroll 修正）
- `onMouseDown captures the pre-click focus state for PlaceCaret`（首击 false / 二次 true / 换字段 false）

证据访问器（`AgentPanel` 公开，标注 `ForTest`，与既有 `showCaptureDemoMessages/conversationMessages` 同类）：
`installLayoutForTest`、`selectedProfileIndexForTest`、`programTextUtf8`、`setProgramTextForTest`、
`pasteFocusedFieldForTest`、`selectProfileForTest`、`lastCaretClickWasFocusedForTest`。

## 3. 构建与测试证据（真实执行）

- 构建环境：`build/ux`，`Visual Studio 18 2026` / x64 / Debug / `NPIDE_BUILD_TESTS=ON` / `NPIDE_GRAMMAR_P1=ON` /
  `NPIDE_GRAMMAR_COMPRESS=ON`；`cmake --build build/ux --config Debug --parallel 4 --target npide_test_ui`。
- 单独编译自证（跨 agent 并行期间）：
  - `build/ux/npide_ui_obj.dir/Debug/AgentPanel.obj` 编译成功；
  - `MSBuild build/ux/tests/npide_test_ui.vcxproj /t:ClCompile /p:SelectedFiles=...agent_panel_r12_test.cpp` 编译成功（0 error）。
- **全量构建（真实执行，2026-11-26 22:18）**：
  `cmake --build build/ux --config Debug --parallel 4 --target npide_test_ui` →
  `npide_test_ui.vcxproj -> D:\DSh workspace\NotePad-LiteIDE\build\ux\tests\Debug\npide_test_ui.exe`（成功，日志 `_logs/r12/build-ux.log`）。
- **ctest 摘要（真实运行，`--output-on-failure`，日志 `_logs/r12/ctest-npide_test_ui.log`）**：
  ```
  Test project D:/DSh workspace/NotePad-LiteIDE/build/ux
      Start 8: npide_test_ui
  1/1 Test #8: npide_test_ui ....................   Passed    8.11 sec

  100% tests passed, 0 tests failed out of 1

  Total Test time (real) =   8.14 sec
  ```
- **本包新增用例单独执行（真实运行，日志 `_logs/r12/ctest-npide_test_ui-r12-tag.log`）**：
  `build\ux\tests\Debug\npide_test_ui.exe "[r12]"` →
  ```
  Filters: [r12]
  Randomness seeded to: 2127823559
  ===============================================================================
  All tests passed (115 assertions in 9 test cases)
  ```
  9 个用例即 §2.3 全部新增用例，115 条断言全绿（含 RAC-93 端到端 `AcpClientOptions::environment` 断言与 RAC-96 去重/首击光标断言）。
- 构建期间出现并已由 lead 修复的跨 agent 阻断（非本包文件）：`src/ui/MainWindow.cpp` 的
  `unique_ptr<LiveAgentBridge>` / `unique_ptr<LiveAgentHostWiring>` incomplete type、`MainWindowLiveWiring.cpp` 私有成员访问；
  修复（新增 `src/ui/LiveAgentHostWiring.hpp`、out-of-line wiring 定义、friend）后本包构建/测试一次通过。


## 4. 风险与说明

- **ABI/行为边界**：`SelectProfile()` 对「本机发现（未保存）」下拉行不再保留 `selectedProfile` 索引，
  快捷设置栏胶囊回退显示 `Profile: <可执行文件名> ▼`（保存档案行为不变）；这是把「env 只可能来自持久化档案」落到 UI 状态层。
- **双因子是最终防线**：即使将来又有新路径绕过编辑时清零（例如 settings/discovery 刷新重新选中），`Launch()` 也会因
  `program` 不匹配而丢弃 `env`，并以精确 `(program,arguments)` 匹配兜底。
- 证据钩子均为默认空/显式 `ForTest` 命名，生产路径不启用 `launchOptionsObserver` 时不产生行为变化。
- 跨 agent 并行构建期间 `build/ux` 仅本包使用；未与其他 agent 共享目录。
