# 十三次审查 bridge-harden 工作报告（T1.1 / T1.1b / T1.3 / T2.1-bridge）

| 项 | 内容 |
|---|---|
| 任务 | task-60：T1.1+T1.3+T2.1(bridge) — 活体桥接层与 `--acp-attach` 内存安全加固 |
| Owner | bridge-harden |
| 基线 | HEAD `44d7ea1`（v1.4.3）+ lead 的 v1.4.4 版本号/MainWindow.hpp 声明（保留未动） |
| 依据 | 51 §2.1/§2.2（LIVE-R13-04/07/09/10/11）· 52 §2.1/§3 · 53 T1.1/T1.3/T2.1 · 54 SR-33/SR-34/SR-35、RAC-102/103/104 |
| 写作用域 | `src/acp/LiveAgentBridge.{hpp,cpp}`、`src/app/App.cpp`、`tests/unit/acp_live_bridge_test.cpp`（未触碰 `src/ui/**`、`src/editor/**`、`src/core/Settings.*`、CMake、版本号） |
| 结论 | 5 项（含 2 个 P0）全部真实存在并已修复；新增 11 个 `[r13]` 用例；`npide_test_acp` 真实全绿（86 用例 / 1629 断言），含真实 `--acp-attach` 子进程 50+5 轮 E2E（2 用例 / 192 断言） |

---

## 1. 漏洞核实与修复（逐项，含修复前证据行号）

> 所有“修复前证据”均按 `git show HEAD:src/acp/LiveAgentBridge.cpp` / `HEAD:src/app/App.cpp`（44d7ea1）核对，**全部属实**；仅“7 个 handler”实测为 **8 个**同模式调用点（多 `fs/read_text_file`）。

### 1.1 LIVE-R13-04（P0）RunHostTask/handler 栈 UAF —— ✅ 真实存在，已根除

修复前证据（HEAD）：
- `LiveAgentBridge.cpp#L349-L397` `RunHostTask()`：postTask 的 lambda 只值捕获 `state`，但 **`task` 内部是调用方的 `[&]` 栈引用**；无 `abandoned` 语义；
- `#L399-L419` `RunHostJsonTask()`：`[&produced, task]` 把**局部 `produced` 引用**带进 UI 队列，超时返回后 UI 执行即写已退栈对象；
- 8 个调用点 `[&]` 捕获栈变量：`HandleEditorOpen #L509-L512`（revision）、`HandleEditorRead #L534-L538`（content）、`HandleEditorApplyEdits #L622-L630`（edits/applied/displayPath）、`HandleEditorSave #L648`、`HandleEditorClose #L667-L668`、`HandleFsReadTextFile #L689-L693`（content）、`HandleFsWriteTextFile #L741-L747`（edits/applied）。

修复（`LiveAgentBridge.cpp`）：
- 新增 `Impl::HostTaskState<T>`（`#L403`）：`std::atomic<bool> done/ok/abandoned` + mutex/cv + `T value`，全部堆上 `shared_ptr` 共享；
- `RunHostTask<T>()`（`#L416`）只值捕获 `[state, task]`；UI lambda 首行 `if (state->abandoned) return;`；超时 / `stopping` 时先 `state->abandoned = true` 再返回（栈帧随后销毁，迟到任务绝不会调用 host）；
- `RunHostJsonTask()`（`#L486`）改为把结果写 `state->value.json`，删除 `[&produced]`；
- 8 个 handler 全部改全值捕获（host 指针、path/displayPath/focus/force/expectedRevision/edits 均按值，结果写 `shared_ptr<HostTaskState<...>>`）：`OpenHostValue #L607`、`ReadHostValue #L638/#L818`、`ApplyHostValue #L732/#L876`；
- 新增 `LiveAgentBridgeOptions::requestTimeoutMs`（hpp `#L117`，默认 **30000ms**，可由测试注入短值；`Start` 快照进 options）。

### 1.2 LIVE-R13-10（P0）`--acp-attach` writer.detach() 栈 UAF —— ✅ 真实存在，已根除

修复前证据（HEAD `src/app/App.cpp#L772-L849`）：writer 线程 `[&]` 捕获 `stopRequested/finish/pipe/writeEvent` 等栈局部；`#L838 writer.detach()` 后函数 return 销毁栈帧并 `CloseHandle`，writer 被 stdin 唤醒即 UAF；`finish` lambda 自身也是 `[&]`（`#L762`）。

修复（`src/app/App.cpp`）：
- 新增 `struct AttachBridgeState`（`#L696`）：`pipe/readEvent/writeEvent/stopEvent/stopRequested/writerExited/mutex/cv/finished/exitCode` 全部 heap `shared_ptr`；两个线程 lambda 均 `[state]` 全值捕获，**不再引用 RunAcpAttachMode 栈**；
- 退出路径：`stopRequested=true` → `SetEvent(stopEvent)` → `CancelIoEx(pipe)` → `CancelSynchronousIo(writer.native_handle())` + `WaitForSingleObject(5s)` 有界等待后 `join()`；仅当 console stdin 不可取消时才 `detach()`，此时线程只持有 heap state（结构上已无栈可访问），且故意不关闭仍被其使用的句柄；`reader` 始终 join；
- 额外修复 E2E 实测暴露的第二个竞态：`CancelIoEx` 可能早于 reader 的首次 `ReadFile`，导致 reader 永久阻塞。把 `AttachPipeRead()`（`#L643`）改为 `WaitForMultipleObjects{readEvent, stopEvent}` 可中断读，reader 循环顶部再检查 `stopRequested`，退出完全确定（50 轮 E2E 由 `#round4 超时` 变为全绿）。

### 1.3 LIVE-R13-07（P1）管道独占 / 受保护 DACL / 禁 Fail-Open —— ✅ 真实存在，已加固

修复前证据：`#L58` `D:(A;;GA;;;OW)` 缺 `P`；`#L893-L897` `CreateNamedPipeW` 无 `FILE_FLAG_FIRST_PIPE_INSTANCE`；`#L177-L192` `EnsureOwnerOnlyDirectory()` DACL 构造失败回落 `create_directories`（Fail-Open）；`#L1285-L1292` `WriteManifestAtomically()` 失败回落 `nullptr` SECURITY_ATTRIBUTES（明文令牌暴露风险）。

修复：
- `kOwnerOnlySddl = L"D:P(A;;GA;;;OW)"`（`#L61`，含受保护位，阻断父目录 ACE 继承）；
- 新增 `ApplyOwnerOnlyAcl()`（`#L195`）走 `SetNamedSecurityInfoW(DACL|PROTECTED_DACL)` 并校验返回值；`EnsureOwnerOnlyDirectory()`（`#L219`）改为返回 `bool+error`，**失败即 `Start()` 失败**，既有弱 ACL `run/` 目录就地修复；
- `WriteManifestAtomically()`：DACL 不可构造/不可写即失败；临时文件创建后**再校验 ACL**才发布（`#L1421+`）；
- `CreateNamedPipeW`（`#L1048-L1053`）：仅首实例（`!pipeReady`）加 `FILE_FLAG_FIRST_PIPE_INSTANCE`，被抢占时 `ERROR_ACCESS_DENIED` → `Start()` fail-closed，后续实例不加该 flag。

### 1.4 LIVE-R13-09（P1）超 4 MiB 响应丢 id —— ✅ 真实存在，已修复（bridge 部分）

修复前证据（`#L837-L841`）：`outFrame.size() > limits::kAcpMaxLineBytes` 时 `MakeError(JsonRpcId{}, ...)` → `"id": null`。

修复：
- `HandleFrame()`（`#L935`）新增 `outRequestId` 输出，把原始请求 `JsonRpcId` 带回；
- `ConnectionWorker()`（`#L988`）超限时用 `requestId` 构造 -32002，并继续服务同批后续帧；
- 帧上限与响应上限分离常量化（hpp `#L64-L65`）：`kLiveAgentMaxRequestFrameBytes` / `kLiveAgentMaxResponseBytes`（后者 `#L988` 使用），`static_assert` 保证前者 == `limits::kAcpMaxLineBytes`；
- 与 host-contract 协同：`HostFailure()`（`#L521-L525`）新增 `kPayloadTooLargeError → -32002`（保留 id），用于 host 侧 >4 MiB 读提前拒绝。

### 1.5 LIVE-R13-11（P2）恒定时间比对 / 令牌擦除 / manifest 身份校验 —— ✅ 真实存在，已修复

修复前证据：`#L128-L137` `unsigned char difference = (unsigned char)(left.size()^right.size())` 8-bit 截断（64 vs 320 字节、令牌后接 256 个 `\0` 会被判相等）；`#L1185-L1201` `raw[32]` 未擦除；`#L963-L978` `RemoveOwnManifests()` 无条件删 `live-agent-<pid>.json`、latest 只校验 pid（TOCTOU/误删）。

修复：
- `ConstantTimeEquals()`（`#L142`）：`std::size_t difference = left.size() ^ right.size();` 再逐字节 `difference |= (a^b)`；
- `GenerateSessionToken()`（`#L1391`）：返回前 `SecureZeroMemory(raw, sizeof(raw))`；
- `ManifestBelongsToThisInstance()`（`#L1125`）：删除前读回 manifest 并校验 `pid` **且** `token`（`ConstantTimeEquals` 本实例令牌），`RemoveOwnManifests()` 两条路径都先校验；路径清空使 `Stop()` 幂等；
- `Stop()` 运行中先置 `stopping`（`RunHostTask` 观察到即置 `abandoned` 并退出所有 worker/host 任务），join 全部线程后清 manifest；`Start()` 前若 `acceptThread.joinable()` 先 `Stop()`（`#L1191`），杜绝二次赋值 joinable `std::thread` 的 `std::terminate`。

---

## 2. 专报：`npide_test_acp` "Debug Error! abort() has been called" 模态框根因

- **触发**：本轮新增的 `RunHostTask()` 在“任务已完成”路径上对**同一个非递归 `std::mutex state->mutex` 嵌套加锁**（外层 `std::unique_lock` 尚未释放，又来一个 `std::lock_guard`）。MSVC Debug CRT 检测到 non-recursive mutex 递归加锁 → `abort()` → 模态框 + exit 3（Release 下为 UB/死锁风险）。因 FakeHost 的 `postTask` 是 inline 执行，全量中第一个命中点是 token-gate 用例的 `ide/status`（前 4 个 live 用例不调用 RunHostTask）。
- **定位方法**：`NPIDE_ACP_TRACE` 语句级埋点（已全部移除）+ `--reporter console --success` 二分，最后一行落在 `RunHostTask mutex locked done=1` 之后。
- **修复**：`RunHostTask()` 只保留一把 `unique_lock`；`done/error/ok` 在锁内读取后直接返回（早退分支由 `unique_lock` 析构自动解锁），并加注释禁止再次嵌套（`LiveAgentBridge.cpp#L456` 附近）。
- **防弹窗 guard（仅本测试 TU，静态初始化早于 main）**：`_CrtSetReportMode(_CRT_WARN|_CRT_ERROR|_CRT_ASSERT, _CRTDBG_MODE_FILE)` + `_CrtSetReportFile(..._CRTDBG_FILE_STDERR)` + `_set_abort_behavior(0, _WRITE_ABORT_MSG|_CALL_REPORTFAULT)` + `_set_error_mode(_OUT_TO_STDERR)` + `setvbuf(stdout/stderr, _IONBF)` + `std::set_terminate` 打印逃逸异常，保证以后任何断言/abort 只打印不弹框、且诊断不被缓冲吞掉。
- **顺带排除项**：`acceptThread` 二次 Start/joinable 析构、worker join、promise/future 均非遗留问题；已另加 `Start()` 的可重入保护与 attach 用例 Stop→Start 成对调用。

---

## 3. 测试证据（真实运行，非编造）

### 3.1 构建（build/bridge，Debug，VS 2026）

```
cmake -S . -B build/bridge -G "Visual Studio 18 2026" -A x64 -DNPIDE_BUILD_TESTS=ON \
  -DNPIDE_GRAMMAR_P1=ON -DNPIDE_GRAMMAR_COMPRESS=ON -DCMAKE_CONFIGURATION_TYPES=Debug
cmake --build build/bridge --config Debug --parallel 4 --target npide_test_acp
cmake --build build/bridge --config Debug --parallel 4 --target NotePadLiteIDE   # 仅用于真实 attach E2E
```

### 3.2 ctest 全量（终态代码）

```
Test project D:/DSh workspace/NotePad-LiteIDE/build/bridge
    Start 11: npide_test_acp
1/1 Test #11: npide_test_acp ...................   Passed   12.64 sec

100% tests passed, 0 tests failed out of 1

Total Test time (real) =  12.64 sec
```

### 3.3 用例/断言明细

```
$ ./npide_test_acp.exe -r compact
All tests passed (1629 assertions in 86 test cases)

$ ./npide_test_acp.exe "*acp-attach*" -r console
All tests passed (192 assertions in 2 test cases)
```

- 既有基线 64 用例（`acp_client 18 + discovery 4 + env_policy 3 + live_bridge 17 + protocol 10 + server 12`）全绿；另含 host-contract 并行新增的 `acp_live_host_test.cpp` 11 例（非本包）。
- 本包新增 11 个 `[r13]` 用例（`tests/unit/acp_live_bridge_test.cpp`）：
  1. `r13 limits keep the 30 s production default`（默认 30s / 帧上限与响应上限独立常量）
  2. `timed-out GUI task is abandoned and the late task is dropped`（注入 250ms 超时 → UI 卡死 → 迟到任务被 abandoned 丢弃，openCalls 不变、连接仍可用）
  3. `timed-out status JSON task owns its result on the heap`（RunHostJsonTask 原 `[&produced]` 路径）
  4. `Stop abandons queued GUI tasks before the worker exits`（运行中 Stop → 队列任务丢弃 → Stop 幂等）
  5. `over-limit response keeps the originating request id`（5 MiB 响应 → -32002 且 `id==720`、同连接后续请求仍响应）
  6. `host payload-too-large error maps to -32002 with the request id`（host `kPayloadTooLargeError` → -32002 + id）
  7. `token comparison covers the whole size_t length width`（64 vs 320 字节尾随 `\0` 被拒绝）
  8. `first pipe instance cannot be squatted`（预抢占同名管道 → `Start()` fail-closed；释放后可正常启动）
  9. `repairs a weak run directory and keeps manifests owner-only`（预置 Everyone 可继承 ACL → Start 修复为 `D:P` 受保护 owner-only，manifest 同）
  10. `Stop deletes only its own manifests and is idempotent`（pid 相同 token 不同 / latest 指向外部 pid → 不删除；二次 Stop 无副作用）
  11. `--acp-attach child exits cleanly across repeated rounds`（真实 GUI 子进程：50 轮 spawn+stdin EOF、5 轮“主窗先消失” reader-first 取消，退出码全 0）
- `acp_client` 的 18 例依赖 `npide_mock_acp_agent.exe`；仅建 `npide_test_acp` 时它们必失败（非本包改动），已额外构建 `--target npide_mock_acp_agent` 使全量绿。

### 3.4 集成树（build/host）attach 用例“稳定失败”定位与终态

host-contract 在 `build/host` 复现 `[attach]` 失败（`acp_live_bridge_test.cpp`：EOF round 0/6 `wait=258` 超时挂住）。**根因不是用例 flake，也不是残留竞态，而是集成树里的 GUI 子进程是旧二进制**：
- `build/host/Debug/NotePadLiteIDE.exe` 时间戳 `00:23`，早于本包 `src/app/App.cpp` 的 LIVE-R13-10 修复（`00:24`，含 `stopEvent` + 可中断 `AttachPipeRead`）。
- 旧 GUI exe 保留“`CancelIoEx` 早于 reader 首次 `ReadFile` → reader 永久阻塞”的竞态，因此“spawn 后立即关 stdin”的快速路径会挂；单轮 E2E 因 reader 已在协议读写中而恰好不触发 → 与 host-contract 观察一致。

处理与验证（终态）：
- 重建 `build/host` 的 `NotePadLiteIDE` 与 `npide_test_acp` 后：
  - `./build/host/tests/Debug/npide_test_acp.exe "[attach]"` → `All tests passed (192 assertions in 2 test cases)`；
  - `ctest --test-dir build/host -C Debug -R npide_test_acp` → `Passed 11.84 sec`，100% passed；
  - `ctest --test-dir build/bridge -C Debug -R npide_test_acp` → `Passed 11.87 sec`，100% passed；
  - `build/bridge` `[attach]` 连续 5 次独立运行 → **5/5 全部 192 断言通过**。
- 用例加固：新增 `WaitForAttachChildExit()`——超时先 `TerminateProcess` 子进程再断言（失败再也不会留下挂起的 GUI 子进程），并在用例开头 `INFO` 输出实际使用的 GUI exe 路径，避免“stale exe”再次被误判为用例问题。
- 集成约定：**改过 `src/app/App.cpp` 后必须重建 `NotePadLiteIDE` 目标再跑 `[attach]` E2E**；`npide_test_acp` 只链接 `npide_acp`，不会自动重建 GUI exe。

---

## 4. 风险 / 残余（如实说明）

1. **ASan 未在本包执行**：本包按 lead 指定的 Debug 配置构建；RAC-102 要求的“ASan 下 100 轮 0 UAF”需在 T2.2 的 ASan 配置（`build/asan` 类）复跑。结构上栈 UAF 已由“全值捕获 + heap shared state + abandoned”消除，队列/attach 用例均可在 ASan 配置直接复用。
2. **`writer.detach()` 仍作为极窄兜底**：仅当 stdin 是 console（`CancelSynchronousIo` 不可取消）时发生；此时线程只持有 heap `shared_ptr<AttachBridgeState>`，无栈访问，进程随后退出。常规 agent 匿名管道 stdin 路径为 CancelSynchronousIo+join（E2E 已覆盖）。
3. **LIVE-R13-09 的非 bridge 子项不在本包**：`readFile()` 整盘读入前 `file_size` 预检（`MainWindowLiveWiring.cpp`，host-contract/ui 写域）、`TextDocument::applyEdits` EOF 纯插漏发 `didChange`（editor 写域）；本包已完成 bridge 侧“超限响应保留 id + 4 MiB 双常量 + host 错误 -32002 映射”。
4. **LIVE-R13-12 的 `queueUiTask` 512 淘汰与 `Ctrl+Z` 提示**属 `src/ui/**`（其他 agent 写域），不在本包。
5. `b1` 线上其它 agent 正在并行修改 `src/ui/**`、`src/acp/LiveAgentHost.hpp` 等；本报告测试证据对应本包文件终态（`LiveAgentBridge.*`/`App.cpp`/`acp_live_bridge_test.cpp`）。

## 5. 主机端需同步点（给 host-contract / ui-app / lead）

1. **错误前缀映射（已落地）**：host 在 `editor/read` / `fs/read_text_file` 超过 4 MiB 时返回 `kPayloadTooLargeError`，bridge 现映射 **-32002** 且保留原请求 `JsonRpcId`；`kWritePermissionDeniedError`（以 `kUntrustedWorkspaceError` 开头）继续映射 -32000，无需再改。
2. **host `postTask` 契约不变**：仍须在 UI 线程执行 `std::function<void()>`；bridge 已保证传入 lambda 不引用 worker 栈，host 可安全延迟执行（超时后 bridge 会丢弃，但 host 侧不应假设任务一定被消费）。
3. **`startLiveAgentBridge`/`stopLiveAgentBridge` 时序**：`LiveAgentBridge::Start()` 现在可重入（已 join 上一线程），但 UI 侧仍应按 LIVE-R13-08 在 `shutdown()` 首行、`openFolder`/`CloseFolder` 严格 stop/restart；`Stop()` 幂等。
4. **`MainWindowLiveWiring` 需实现** `openFileQuietly/saveTabQuietly/closeTabQuietly`（MainWindow.hpp 已声明）后，bridge 的 open/save/close 才会真正非模态、不抢焦点（LIVE-R13-05/06）。
5. **`--acp-attach` 子进程**：`RunAcpAttachMode` 退出现在保证 reader 可中断、writer 可取消/有界 join；E2E 需要 `NotePadLiteIDE.exe` 与测试 exe 同 build 树（`FindGuiExecutable` 已探测），如未构建则 attach 用例 SKIP。
6. 真实 attach E2E 会使用 `<exeDir>/userdata/run` 下的 manifest；测试结束会删除本进程 manifest，保持 `dist/**` 洁净（LIVE-R13-12 收尾要求）。

## 6. 复现命令

```bash
cd "/d/DSh workspace/NotePad-LiteIDE"
export PATH="/d/VS2026/VS2026/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin:$PATH"
cmake --build build/bridge --config Debug --parallel 4 --target npide_test_acp
ctest --test-dir build/bridge -C Debug -R npide_test_acp --output-on-failure
# 只看本包：
./build/bridge/tests/Debug/npide_test_acp.exe "[r13]" -r console
# 真实 attach E2E（需先建 GUI exe）：
cmake --build build/bridge --config Debug --parallel 4 --target NotePadLiteIDE
./build/bridge/tests/Debug/npide_test_acp.exe "*acp-attach*" -r console
```
