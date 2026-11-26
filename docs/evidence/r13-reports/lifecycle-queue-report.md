# 十三次审查 T2.1（UI 部分）lifecycle-queue 工作包报告

- 任务：`task-62`（owner `lifecycle-queue`）
- 依据：`51` §2.2、`52` §3、`53` T2.1(UI)、`54` SR-35 / RAC-104 / RAC-105
- 基线：`44d7ea1` v1.4.3（lead 已改版本号 1.4.4，并在 `MainWindow.hpp` 预声明
  `restartLiveAgentBridgeForWorkspace()`，该声明未被删改）
- 写作用域：`src/ui/MainWindow.{cpp,hpp}`、`src/ui/MainWindowDocuments.cpp`、
  `src/ui/MainWindowCommands.cpp`、`tests/ui/`（未改 `MainWindowLiveWiring.*`、`src/acp/**`、
  `src/app/App.cpp`、TextDocument、CMake、版本号）

## 1. 漏洞核实（v1.4.3 实证，均属实）

| 漏洞 | 结论 | v1.4.3 证据 |
|---|---|---|
| `LIVE-R13-08` `openFolder` 切目录不重启桥 | 属实 | `MainWindowDocuments.cpp:313-315` 直接 `startLiveAgentBridge()`；而 `MainWindowLiveWiring.cpp:316` 的 `startLiveAgentBridge()` 在 `IsRunning()` 时**早退**，桥仍锁旧 `workspaceRoot_`/旧 `run/live-agent.json` |
| `LIVE-R13-08` `CloseFolder` 不停桥 | 属实 | `MainWindowCommands.cpp:378-393` 只清 `workspaceRoot_`，全函数无 `stopLiveAgentBridge()` |
| `LIVE-R13-08` `shutdown()` 先拆 tabs_ 后停桥 | 属实 | `MainWindow.cpp:981-1018` 无停桥；仅 `~MainWindow()`（`MainWindow.cpp:175`）兜底，此时 `tabs_.clear()`/`editor_.setDocument` 已执行 |
| `LIVE-R13-12` 队列 `erase(begin())` 静默丢任务 | 属实 | `MainWindow.cpp:1400` `if (pendingTasks_.size() > 512) pendingTasks_.erase(pendingTasks_.begin());`（>512 时每来一个新任务丢最旧一个） |
| `LIVE-R13-12` Ctrl+Z 提示被立即覆盖 | 属实 | `MainWindowLiveWiring.cpp:247` `setTransientMessage("外部 Agent 已编辑 …（可 Ctrl+Z 单步撤销）")`（4 s 普通 transient）→ 随后的 save/close 路径 `MainWindowDocuments.cpp:538-539` `updateStatusBar()` + `setTransientMessage("已保存")` 立即覆盖；`MainWindowLiveWiring.cpp:304-306 showStatusHint` 也走同一 transient |

## 2. 改动明细

### 2.1 `LIVE-R13-08` 生命期同步

1. **`MainWindow::restartLiveAgentBridgeForWorkspace()`** 实现于 `MainWindow.cpp:1446-1459`：
   先 `stopLiveAgentBridge()`，再仅当 `services_->settings.acp.externalAgentApi == true` 且
   `workspaceRoot_` 非空时 `startLiveAgentBridge()`；未启用/无工作区则只停止。
2. `MainWindowDocuments.cpp:311-315`：移除 v1.4.3 的直接 `startLiveAgentBridge()` 片段，改为在
   `workspaceRoot_` 更新 + `updateTrustBanner()` + LSP 根刷新 + `updateStatusBar()` 之后调用
   `restartLiveAgentBridgeForWorkspace()`（新根、新 manifest）。
3. `MainWindowCommands.cpp:378-386`：`CloseFolder` 在 `workspaceRoot_.clear()` 之后**立即**
   `stopLiveAgentBridge()`，再清 LSP 根/状态栏。
4. `MainWindow.cpp:985-990`：`shutdown()` 函数体**第一条语句**即 `stopLiveAgentBridge()`
   （先停桥再做 KillTimer / 关面板 / `tabs_.clear()` / `editor_.setDocument(nullptr)`）；
   `stopLiveAgentBridge()` 本身对空指针幂等，`~MainWindow()`（`:177`）保留兜底调用。

### 2.2 `LIVE-R13-12` UI 任务队列（不丢任务）

- `MainWindow.cpp:1420-1445` 重写 `queueUiTask()`：
  - 去掉 `erase(begin())`，**绝不淘汰**；
  - `pendingTasks_.size() >= kMaxPendingUiTasks(4096)` 时置 `runInline`，**在锁外**同步执行该任务
    （任务仍在 `!quitting_` 时可执行），否则入队并保持原有
    `PostMessageW(hwnd_, kMessageQueuedTasks)` 唤醒语义；
  - 持锁期间不执行任何任务 → `onQueuedTasks()`/`flushUiTasks()` 不会与 `taskMutex_` 死锁；
  - 对外签名 `void queueUiTask(std::function<void()>)` 不变。
- `MainWindow.hpp:146-149` 新增可测策略常量/纯函数
  `kMaxPendingUiTasks = 4096`、`ShouldInlineUiTask(pendingSize)`。

### 2.3 `LIVE-R13-12` Agent 编辑状态栏提示（不被覆盖）

- `MainWindow.hpp`：新增 `kAgentStatusHintLifetimeMs = 8000`、
  `AgentStatusHintActive(expiresTick, nowTick)`、`TransientMessageMayOverride(...)`（纯函数，供
  `npide_test_ui` 断言），声明 `void setAgentStatusHint(std::string)` 与成员
  `agentStatusHint_` / `agentStatusHintExpiresTick_` / `agentHintTimer_`。
- `MainWindow.cpp`：新增文件级 timer id `kTimerAgentHint = 15`（`:81`）；
  `setAgentStatusHint()`（`:2999-3022`）设置 8 s 独立 timer 并立即上屏；
  `onTimer()` 新增 `kTimerAgentHint` 分支（`:1350-1360`）到期清除；
  `setTransientMessage()`（`:2986-2997`）在 hint 有效期内**拒绝普通消息覆盖**；
  `kTimerMessage`（普通 4 s）到期时也不清 hint（`:1340-1348`）；
  `~MainWindow()`/`shutdown()` 均 KillTimer(`kTimerAgentHint`)。
- `MainWindowCommands.cpp:997-1005`：`updateStatusBar()` 在 `statusBar_.setState(...)` 之后，
  若 hint 仍在有效期内则**重新写回** transient，保证任何 save/close/selection 状态刷新都不会清掉它。
- 保留 `applyEdits` 的“单步撤销”语义：hint 文本由调用方决定（见 §5 接线点）。

### 2.4 测试（`tests/ui/ui_lifecycle_queue_test.cpp`，新增，属 `tests/ui/` 可写域）

不依赖 HWND（`MainWindow` 只构造不建窗，`invalidateAll`/`SetTimer` 对空 `hwnd_` 均安全）：

1. `LIVE-R13-12: queueUiTask never evicts pending tasks`：通过生产路径
   `queueUiTask()`+`flushUiTasks()` 提交 1 / 513 / 600 / 4096 / 8192 个任务，断言执行数等于提交数
   （v1.4.3 在 513 处会丢 1 个；4096 恰好排队、8192 中 4096 走锁外同步执行）。
2. `queue admission cap policy`：0/1/512/4095 → 入队；4096/4097 → inline。
3. `agent hint 8 s lifetime policy`：0 表示未激活；`expires=8000` 在 7999 仍激活、8000 到期；
   `TransientMessageMayOverride` 与其互反。
4. `updateStatusBar/save cannot clear the agent hint`：生产路径
   `setAgentStatusHint → updateStatusBar → setTransientMessage("已保存")` 三步后 transient 仍为
   hint 文本（第二/第三次 Agent 编辑会替换为最新 hint）。

## 3. 构建与测试（真实运行）

环境：`build/lifecycle`（VS 2026 18, x64, Debug, `-DNPIDE_BUILD_TESTS=ON -DNPIDE_GRAMMAR_P1=ON
-DNPIDE_GRAMMAR_COMPRESS=ON`，`NPIDE_PYTHON` = 真实 venv python）。一次一 target、`--parallel 4`。

```
cmake --build build/lifecycle --config Debug --parallel 4 --target npide_test_ui   → 成功
cmake --build build/lifecycle --config Debug --parallel 4 --target NotePadLiteIDE    → 成功
```

（过程中曾出现两次**跨工作包瞬态**编译错误：先 `src/acp/LiveAgentBridge.cpp` 因 `bridge-harden`
在途缺 `SetNamedSecurityInfoW` 声明，后 `src/ui/MainWindowLiveWiring.cpp` 因 `host-contract` 在途缺
`LspManager`/`SessionManager` 完整类型；两者修复后 `npide_acp_obj`/`npide_ui`/两 target 在**最终树**
重新编译链接全部通过，终态验证见下。）

本包定向用例（真实可执行文件）：

```
./build/lifecycle/tests/Debug/npide_test_ui.exe "[v144]"
Filters: [v144]
===============================================================================
All tests passed (26 assertions in 4 test cases)
```

ctest 摘要（`ctest --test-dir build/lifecycle -C Debug -R npide_test_ui --output-on-failure`）：

第 1 次：
```
test cases:  205 |  203 passed | 1 failed | 1 skipped
assertions: 8281 | 8280 passed | 1 failed
0% tests passed, 1 tests failed out of 1
```
失败为 `ui_popup_interaction_test.cpp:236` 的 `RAC-26` 弹窗点击竞态用例
（`elapsedMs=153.5 found=1 id=0`，与本次改动无关，CPU 高负载下的既有计时竞态）。**立即重跑**：
```
1/1 Test #8: npide_test_ui ....................   Passed    7.82 sec
100% tests passed, 0 tests failed out of 1
Total Test time (real) =   7.83 sec
```

**最终树（含 `host-contract` 接线后的 `MainWindowLiveWiring.cpp`）再次全量重建并复跑**：
```
cmake --build ... --target npide_test_ui  →  npide_test_ui.exe 链接成功
./build/lifecycle/tests/Debug/npide_test_ui.exe "[v144]"
===============================================================================
All tests passed (26 assertions in 4 test cases)

ctest --test-dir build/lifecycle -C Debug -R npide_test_ui --output-on-failure
1/1 Test #8: npide_test_ui ....................   Passed    5.59 sec
100% tests passed, 0 tests failed out of 1
```

同一最终树上再次增量构建 GUI 目标也通过：
```
cmake --build build/lifecycle --config Debug --parallel 4 --target NotePadLiteIDE
NotePadLiteIDE.vcxproj -> ...\build\lifecycle\Debug\NotePadLiteIDE.exe   → 成功
```

GUI smoke（唯一 1 次，`--portable` 隔离在 build 树内，无残留 dist）：

```
./build/lifecycle/Debug/NotePadLiteIDE.exe --smoke 1200 --portable  → EXIT=0
```

## 4. 未执行项与如实说明（GUI E2E）

`openFolder 切目录后 run/live-agent.json 的 workspaceRoot 更新 / CloseFolder 后 manifest 消失 /
shutdown 先停桥` 的 **GUI 级 E2E 未在本包执行**，原因：
- 该验收需要真实打开文件夹对话框（或二实例转发）并在窗口生命周期内采样 manifest；本包被限定
  “最多 1 次快速 smoke”，已用于启动/关闭无崩溃自检；
- `MainWindowLiveWiring.*`（host-contract 所有）是桥接实例的唯一操作面，本包不得改动，故没有在
  测试内建立 `LiveAgentBridge` 的注入/替换缝。
- 已用静态复核 + 单测闭环：`openFolder` 只经 `restartLiveAgentBridgeForWorkspace()` 启动桥
  （`MainWindowDocuments.cpp:315`）、`CloseFolder` 立即 stop（`MainWindowCommands.cpp:384`）、
  `shutdown()` 首语句 stop（`MainWindow.cpp:990`）。
- 建议由 T2.2 发版门禁（RAC-104）在完整宿主 GUI 矩阵执行：①带工作区 A 启动并确认
  `userdata/run/live-agent.json.workspaceRoot == A`；②二实例转发目录 B，确认 manifest 根切到 B
  （旧进程管道已停）；③执行“关闭文件夹”，确认 `run/live-agent.json` 被删除；④注销窗口后确认
  无残留 manifest。

## 5. 给 lead / host-contract 的接线点（本包未改 `MainWindowLiveWiring.*`）

`LIVE-R13-12` 的 `setAgentStatusHint(std::string)` 已就绪。**`host-contract` 已在本次并行工作中完成
接线**（最终树实测）：`src/ui/MainWindowLiveWiring.cpp:578`（`applyEdits` 成功提示）、`:666`
（`showStatusHint`）、`:717`（接口开启但工作区未受信提示）均已调用 `setAgentStatusHint(...)`，
与本包 API 一致、最终 `npide_test_ui` 全绿。下述接线点保留作为验收/回归对照：

1. **首选单点**：`src/ui/MainWindowLiveWiring.cpp:304-306`
   ```cpp
   void LiveAgentHostWiring::showStatusHint(const std::string& text) {
       window_.setAgentStatusHint(text);   // was: window_.setTransientMessage(text);
   }
   ```
   该函数是桥接 `HandleEditorApplyEdits` 成功后的最后一次提示写入，改一处即让 8 s 独立 timer 生效。
2. `src/ui/MainWindowLiveWiring.cpp:246-247`（`applyEdits` 内部）
   `window_.setTransientMessage("外部 Agent 已编辑 " + fileName + "（可 Ctrl+Z 单步撤销）")`
   建议同步改为 `window_.setAgentStatusHint(...)`（或删除，由 §5.1 统一写入；两者都在 UI 线程，
   后者最后执行会胜出）。
3. 提示文案：桥接侧 `showStatusHint("外部 Agent 已编辑 " + displayPath)` 目前**不含** Ctrl+Z 文案，
   建议在 §5.1 处追加 `"（可 Ctrl+Z 单步撤销）"`，保证最终显示的是可撤销提示。
4. `setTransientMessage` 在 hint 生命周期内会**静默忽略**普通 transient（含“已保存”等），这是
   “不被覆盖”的实现语义；8 s 后自动恢复普通 transient。如希望更快，可调
   `kAgentStatusHintLifetimeMs`（公共常量）。

## 6. 风险与遗留

1. **队列满时 inline 执行的线程语义**：`MainWindowLiveHost::postTask` 契约要求任务必须在 UI
   线程执行；队列满（4096）时本实现按任务书要求“锁外同步执行”，若生产者是桥接 worker 线程，
   则该任务会在非 UI 线程执行。这是“绝不丢”与“30 s 立即失败”二选一下的既定取舍（签名 `void`
   无法回传失败）。彻底解法需 `LiveAgentHost::postTask` 改为返回 `bool`/错误码（属 `src/acp/**`，
   不在本包写域），建议作为 v1.4.5 或 T2.2 复核项记录。
2. **退出竞态**：`queueUiTask` 的 inline 分支在 `quitting_` 时跳过任务（与既有
   `onQueuedTasks()` 的 `if (quitting_) break;` 一致），属全局退出语义，不影响 RAC-105 的正常
   运行期“零静默丢任务”。
3. **提示所有权窗口**：8 s 内普通 transient 被抑制是产品语义选择；若后续 UX 要求“用户主动操作
   应优先”，可在 `setTransientMessage` 中区分来源再放开。
4. 首轮 ctest 的 `ui_popup_interaction_test.cpp` 失败为既有计时竞态（重跑即过），未触及本次改动
   文件；已在 §3 如实记录。

## 7. 改动文件清单

- `src/ui/MainWindow.hpp`（新增 policy 常量/纯函数、`setAgentStatusHint` 声明、3 个成员、2 个测试钩子）
- `src/ui/MainWindow.cpp`（shutdown 首行停桥、restart 实现、queueUiTask 重写、agent hint 实现与 timer、
  `setTransientMessage` 抑制、测试钩子实现）
- `src/ui/MainWindowDocuments.cpp`（`openFolder` 改用 restart）
- `src/ui/MainWindowCommands.cpp`（`CloseFolder` 停桥、`updateStatusBar` 保留 hint）
- `tests/ui/ui_lifecycle_queue_test.cpp`（新增 4 个用例 / 26 断言）
