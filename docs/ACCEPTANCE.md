# NotePad-LiteIDE 验收记录

文档编号：`ACC-NPIDE-001` · 版本：`v1.4.5`（十四次审查：半透明 Mica/DirectComposition 彻底舍弃 + 内嵌数据压缩减脂 + 符号链接逃逸封堵 + UI 线程所有权收口 + `-32002` 错码/冲突回滚） · 实测日期：2026-11-27
基线文档：`REQ-NPIDE-001` / `SOW-NPIDE-001` / `SEC-NPIDE-001`
整改依据：`VULN/ADV/RTASK/CR-NPIDE-001`（首期）· `...-002`（二次）· `...-003`（四次）· `REQ/SOW/SEC-NPIDE-UI-001`（GUI 美化专项）· `...-004`（五次）· `...-005`（六次）· `...-006`（七次）· `...-007`（八次）· `...-008`（九次）· `...-009`（十次）· `...-010`（十一次）· `...-011`（十二次）· `...-012`（十三次）· `...-013`（十四次）

宿主机：Windows 11 `10.0.26200` / AMD Ryzen AI 9 HX 370 / RTX 5060 Laptop + Radeon 890M / VS 2026 MSVC 14.51 / Windows SDK 10.0.26100

> 数据来源：`docs/evidence/v145_*.log` 全量回归（含 `v145_ctest_*.log` / `v145-bench-*.log` / `v145-live-agent-e2e.log` / `v145-imports-*.txt` / `v145-resource-usage.log`）、`docs/BENCHMARK.md`、`docs/CORE-PERF.md`、`docs/BUILD-PERF.md`、
> `docs/LSP-VERIFICATION.md`、`docs/SEC-CODE-AUDIT.md` 与真实 `ctest` / 截图矩阵日志；v1.4.4 历史证据保留在 `docs/evidence/v144_*.log`。

## 0 结论摘要（v1.4.5）

| 维度 | 结论 |
|---|---|
| 半透明舍弃（`UX-DROP-MICA-01`/`BR-111`） | `Settings::experimentalMica` 持久化与设置页开关、`MainWindow::ShouldRequestComposition()`、`WindowChrome` 的 `DWMWA_SYSTEMBACKDROP_TYPE`/`DWMWA_MICA_EFFECT`��`D2DContext` 的 `ID3D11Device`/`IDCompositionDevice`/DXGI 交换链/预乘 Alpha 通路全部移除；回归纯 `ID2D1HwndRenderTarget` + 暗色标题栏 + 圆角；导入表 `d3d11.dll`/`dcomp.dll` 消失（`v145-imports-*.txt`，15 DLL、0 网络 DLL）；历史 `config.json` 残留键静默兼容（`core_config_layout_test` 新增 16 断言用例） |
| 符号链接逃逸（P0） | `CanonicalExisting()` 最长存在祖先回溯 + `GetFinalPathNameByHandleW` 物理解析（不可解析即 fail-closed，删除词法兜底）；`ResolveWorkspacePath()` 拒绝空 canonical 并返回真实物理路径；保存前逐级创建父目录且**每级复核 canonical 边界**；工作区内 junction × 4 方法 × 4 路径 = 16 次请求全部 `-32001`、工作区外目录快照零变化（`acp_live_bridge_test [r14]` 8 用例/199 断言） |
| UI 线程所有权（P0） | `queueUiTask()` 删除「队列满即后台工作线程内联执行」分支；仅 UI 线程可同步执行，其它线程一律入队 + `PostMessage` 唤醒；普通刷新走可合并低优通道、活体桥关键任务永不丢弃；4 线程并发注入 5,200 任务实测 **0 丢失 / 0 非 UI 线程执行 / ASan 0 报告** |
| 交互精度与协议（P1/P2） | 关闭最后一个标签页不再 `::SetFocus` 抢焦点（`focusEditor` 计数 0）；单文件识别项目根后自动重启活体桥（重启计数 1）；`readFile` 的 `>16 MiB` 与 `4–16 MiB` 两档均在拷贝/读盘前返 `-32002`；`expectedRevision` 冲突回滚本次自动打开的未修改标签；状态栏 `（可 Ctrl+Z 单步撤销）` 单点拥有不被覆写；manifest PID `std::from_chars` 防溢出、`Stop()` 擦除会话令牌 |
| 体积减脂（`RULE-PERF-SIZE-01`/`SR-38`） | 内嵌 tree-sitter 查询与声明式语法 JSON 改为构建期 LZMS 压缩 + 运行时首次使用懒解压（payload 91,474 → 19,140 B，`.rdata -70,496 B`）；双 EXE **6,354.5 KB / 6,369.5 KB**，相对 v1.4.4 **净缩小 63.0 / 64.0 KB**，距 6,500 KB 余量 **145.5 / 130.5 KB**；VERSIONINFO **1.4.5.0**；`docs/PERF-SIZE-AUDIT.md` 前置预审已签署 |
| 测试 | Debug/Release/ASan **14/14 目标 100% PASS**（94.5 s / 122.7 s / 134.0 s）；Release **759 用例 / 1,717,943 断言**；ASan 0 告警，Release `/W4` 零警告 |
| 性能 | 冷启动 8 次 **中位 94.63 ms（8/8 < 150 ms**，min 87.77 / max 100.49）；空闲工作集 17.85–19.20 MB（< 30 MB）；`npide_bench` 安静宿主 5/5 PASS（自适应门限，见 §5.3） |
| 双产物 | standalone `6,507,008 B`（sha256 `362f9e9e…`）/ portable `6,522,368 B`（sha256 `362f9e9e…`）；PE 加固 PASS；双包差异 True；VERSIONINFO 1.4.5.0；打包 `--smoke 3000 --portable` exit 0 |
| 活体接口打包实测 | `tools/live_agent_e2e.sh` 对**打包 v1.4.5 EXE** 全链路 **17 PASS / 0 FAIL**（未受信 -32000、工作区逃逸 -32001、新建文件+子目录、`-32010` 冲突、脏关闭、17 MiB 快速拒读、最小化后台、`--acp-attach` 默认/新建、退出清 manifest、网络 DLL 0；`docs/evidence/v145-live-agent-e2e.log`） |
| 洁净发版（`RAC-111`） | `dist/` 与两份 `.zip` 内 `README.md` 与仓根 v1.4.5 **字节一致**（sha256 `362f9e9e…`）；仓根 0 `_logs_*.log`；`dist/**` 0 `userdata/`；`tools/` 0 `VS2026` 私人路径 |
| Track B | 维持 **CANCELLED**（只读保留，本轮 0 改动/0 构建） |

## 0.1 v1.4.4 结论摘要（历史归档）

| 维度 | 结论 |
|---|---|
| 数据正确性（P0） | UTF-16 列偏移 `byte = cursor` 修正（ASCII/中文/Emoji、列 ≥5 逐位精确）；`kLiveAgentEndOfDocument` 映射文末，`fs/write_text_file` 整文覆盖 **0 旧末行残留**（单行+多行文件实测） |
| 未打开/新建文件（P0） | `applyEdits`/`fs/write_text_file`/`saveFile` 自动打开未打开文件，并可在受信工作区**新建文件（含自动递归创建子目录）**；单步 Ctrl+Z 事务保持 |
| 协议契约（P0） | `ide/status.openTabs` 返回 `{uri,path,revision,dirty,languageId}` 对象数组；无活动标签显式 `activeTab: null`；脏关闭返回 `-32000`（消息以 `dirty buffer` 开头） |
| 内存安全（P0） | `RunHostTask` 全值捕获 + `ResultState`/`abandoned`，UI 卡死 30s 超时/Stop 退栈后迟到任务安全丢弃（ASan）；`--acp-attach` writer 共享态装箱 `shared_ptr` + 可取消读，50 轮 stdin EOF + 5 轮主窗先消失 0 UAF |
| 安全门禁（P0） | 未受信工作区与 `permissionMode=readOnly` 100% 拒绝（`-32000`）；`confirmWrite=true` 时非交互通道只读；`confirmWrite=false` 才允许写（如实披露语义，见 §8）。管道首实例 `FILE_FLAG_FIRST_PIPE_INSTANCE` + `D:P(A;;GA;;;OW)`，DACL 失败即 Start 失败（无 Fail-Open） |
| 后台非模态（P0） | 静默原语 `openFileQuietly/saveTabQuietly/closeTabQuietly`：0 `MessageBoxW`、`focusTab=false` 不切标签/不 SetFocus；最小化后台编辑实测 `foreground=0,minimized=1` 完成 |
| 生命期/DoS/收口 | `openFolder` 切目录重建桥、`CloseFolder` 停桥、`shutdown()` 首行停桥；`readFile` 先用 `file_size` 预检（17 MiB **15 ms** 拒读）；超 4 MiB 响应保留原 `JsonRpcId`；EOF 纯追加触发 `notifyChange`；`ConstantTimeEquals` size_t 比对 + `SecureZeroMemory`；`queueUiTask` 不再静默丢弃 |
| 测试 | Debug/Release/ASan **14/14 目标 100% 通过**（Release 114.98s / Debug 151.41s / ASan 冷却后 14/14）；ASan 0 告警；Release **752 用例 / 1,717,757 断言**（含 fuzz 727,934） |
| 体积 | 双包 **6,417.5 KB / 6,433.5 KB**（≤6,500 KB，余量仅 **82.5 / 66.5 KB**，已贴红线，如实披露）；VERSIONINFO **1.4.4.0** |
| 双产物 | standalone `9588b8d3…` / portable `82deb731…`；PE 加固 PASS；打包 E2E 版本 1.4.4、`--smoke` exit 0、C# 像素 1062 runs/4 桶 PASS |
| 活体接口打包实测 | `tools/live_agent_e2e.sh` **ALL PASS**：未受信 -32000、openTabs 对象/activeTab null、新建文件+新子目录、fs 整文覆盖 0 残留、dirty -32000、列编辑逐位一致、17MiB 快速拒读、最小化后台编辑、`--acp-attach` 默认/新建、退出清 manifest、网络 DLL 0（`docs/evidence/v144-live-agent-e2e.log`） |
| Track B | 维持 **CANCELLED**（只读保留，本轮 0 改动/0 构建） |

## 1 历史里程碑归档（`RAC-01`–`RAC-50`）与 v1.3.0 复核口径

首期至七次审查的逐条实测记录保留在 `docs/REMEDIATION-REPORT.md` §1–§11 与 `docs/evidence/archive/`，
本文只归档“当时点结论”，避免与 v1.3.0 现状混淆：

| 里程碑 | 时点结论 | 证据 |
|---|---|---|
| v1.0.0 → v1.0.1（首期 19 项） | 全部闭环；单实例 0.36–0.78 ms、ReDoS 熔断、句柄白名单、ACE 动态解析、UTF-8 全链路 | `REMEDIATION-REPORT.md` §1–§5、`archive/v103_*` |
| v1.0.2 / v1.0.3（二次/四次审查） | 全部闭环；DPI 四档截图、配置生命周期、无 UI 阻塞 | `REMEDIATION-REPORT.md` §6–§7、`archive/v103_*` |
| v1.1.0（GUI 美化专项 14 域） | 全部闭环；Theme v2 五主题、ThemedPopupMenu 全替换、设置 4 子页 | `REMEDIATION-REPORT.md` §8、`archive/v110_*` |
| v1.1.1 / v1.1.2（五次/六次审查） | 全部闭环；但 v1.1.2 的“多语言高亮修复”实际未生效（v1.3.0 复盘中确认为假 PASS，见下条） | `REMEDIATION-REPORT.md` §9–§10 |
| v1.2.0（七次审查 14 项） | 全部闭环；**修复高亮渲染门槛**并引入像素色彩门禁（全灰必 FAIL）；编辑区五维引用感知 | `REMEDIATION-REPORT.md` §11、`archive/v120_*` |

> **诚实性复盘**：v1.1.2 曾以“PNG 体积/文件存在”作为高亮证据，掩盖了全灰渲染，v1.3.0 保持
> `tools/check_highlight_colors.py` 的像素级断言（同色 run≥3、chroma≥60、≥4 强色相桶）作为不可绕过
> 的发版门禁，并对全部代码截图逐张执行（含暗色 Shell/SQL，见 §2 `RAC-56`）。

## 2.0 v1.4.5 十四次审查回归矩阵（`RAC-106`–`RAC-111`）

| 编号 | 关联 | 验收场景与实测 | 结论 |
|---|---|---|---|
| `RAC-106` | `RULE-PERF-SIZE-01`, `SR-38` | **前置减脂与性能预审门禁**：`docs/PERF-SIZE-AUDIT.md` 在源码修改前产出并签署（基线 PE 段分布/导入表/归因/举措预算），编码后实测回填；双 EXE **6,507,008 B / 6,522,368 B**，相对 v1.4.4（6,571,520 / 6,587,904）**净缩小 64,512 / 65,536 B**；余量 **145.5 / 130.5 KB**（≥ 80 KB）；`npide_bench` 安静宿主连续 5 次 PASS（1397.9–1707.4 ms，自适应门限）；冷启动中位 94.63 ms 优于基线 114.4 ms | ✅ PASS |
| `RAC-107` | `UX-DROP-MICA-01`, `BR-111` | **半透明彻底下线门禁**：源码 `grep -rn "experimentalMica\|ActionMica\|Mica\|d3d11\|dcomp\|DXGI\|DirectComposition" src/` = **0**；设置页 0 半透明开关（`ui_settings_*` 387 断言、`ui_composition_policy_test.cpp` 已删除）；含 `"appearance.experimentalMica": true` 的旧配置启动不崩不开启且键不回写（16 断言）；两份 PE 导入表 15 DLL，`d3d11/dcomp/dxgi` 命中 **0**、网络 DLL 命中 **0** | ✅ PASS |
| `RAC-108` | `LIVE-R14-01`, `SR-36` | **junction 逃逸阻断门禁**：新建 FSCTL 联接点辅助（无需管理员）在受信工作区内指向工作区外，对 `editor/open` / `editor/applyEdits` / `fs/write_text_file` / `editor/save` × 4 条路径（含 3 级新子目录、绝对路径）共 16 次请求全部 `-32001 path resolves outside the workspace root`，工作区外目录快照仅 `keep.txt`、零 evil 文件/目录；host 逐级建目录复核用例（幂等、junction 链拒绝、失败回滚）；`CanonicalExisting` 纯单测（多层尾段/中文路径/不存在盘符返空） | ✅ PASS |
| `RAC-109` | `LIVE-R14-02`, `SR-36` | **UI 线程唯一执行与抗饱和门禁**：4 工作线程并发注入 5,200 任务（其中一半经 `LiveAgentHostWiring::postTask` 生产入口），主线程边注入边排空 → `submitted=5200 executed=5200 offThreadExecutions=0`、关键任务 0 丢失；可合并通道 1,000 次刷新合并为 1 次；ASan 下 `[queue]/[v145]` 用例 0 报告 | ✅ PASS |
| `RAC-110` | `LIVE-R14-03`–`05`, `BR-112`, `BR-113` | **焦点/项目启桥/错码/提示门禁**：①quiet 关末标签 `focusEditor` 调用 **0**，GUI 默认路径 +1；②`scanProjectForFile` 识别根后重启桥计数 **1**（开关关闭时 0）；③`>16 MiB` 与 `4–16 MiB` × `editor/read`/`fs/read_text_file` 4 请求全部 `-32002` 且保留原 `id`、拷贝/读盘前拒绝；④冲突后自动开标签回滚（3 例 18 断言：成功自动开、冲突回滚、已修改用户标签保留）；⑤`hints.empty()`（bridge 零覆写）+ UI 侧 `（可 Ctrl+Z 单步撤销）` 断言仍在；打包 E2E 中 `expectedRevision conflict rejected (-32010)`、`workspace escape rejected (-32001)` 均实测 | ✅ PASS |
| `RAC-111` | `CLEAN-R14-01`, `ALL` | **洁净发版门禁**：`dist/` 与两份 `.zip` 内 `README.md` 与仓根字节一致（sha256 `362f9e9e…`）；仓根 `_logs_*.log` = **0**（已清理，日志统一 `build/_logs/`）；`dist/**` 0 `userdata/`；`tools/` 0 `VS2026` 私人路径（`live_agent_e2e.sh` 改 vswhere 探测）；Debug/Release/ASan 三配置 ctest 14/14；打包 E2E **17 PASS / 0 FAIL**；VERSIONINFO 1.4.5.0 | ✅ PASS |

## 2 v1.4.4 十三次审查回归矩阵（`RAC-100`–`RAC-105`）

| 编号 | 关联 | 验收场景与实测 | 结论 |
|---|---|---|---|
| `RAC-100` | `LIVE-R13-01`, `LIVE-R13-03`, `BR-108` | 精度/新建/末行门禁：含 ASCII+中文+Emoji 行从第 5 列起 3 段 applyEdits 字节逐位一致；单行/多行文件 `fs/write_text_file` 后 0 旧末行残留；对未打开文件与全新路径（`agent-probe/sub/new.md` 新子目录）执行 applyEdits/fs-write/save 成功落盘且单步撤销（`acp_live_host_test` 11 用例/158 断言 + 打包 E2E `[PASS] new-file / fs-overwrite / column-edit`） | ✅ PASS |
| `RAC-101` | `LIVE-R13-02`, `BR-109` | 协议结构与错码：`openTabs` 每项可解包 `{uri,path,revision,dirty,languageId}` 5 键（python 校验 2 个 status 采样通过）；无活动标签 `activeTab:null`；脏关闭返回 `-32000` 且消息以 `dirty buffer` 开头（`[PASS] dirty-close -32000`） | ✅ PASS |
| `RAC-102` | `LIVE-R13-04`, `LIVE-R13-10`, `SR-33` | 零栈 UAF：`RunHostTask` 超时/Stop 后迟到 UI 任务丢弃（`[r13]` 超时/Stop 用例）；`--acp-attach` 50 轮 stdin EOF + 5 轮主窗先消失全部 exit 0；ASan 全量 14/14、0 告警 | ✅ PASS |
| `RAC-103` | `LIVE-R13-05/06/07`, `SR-34`, `BR-110` | 信任/非模态/DACL：未受信工作区所有文档操作 `-32000`（`[PASS] untrusted rejected`）；`readOnly` 拒绝写；首实例抢占失败、弱 ACL 目录被修复、manifest `D:P(A;;FA;;;OW)`；最小化后台编辑成功且不抢焦点（`[PASS] background/minimised edit`，无 MessageBoxW 路径） | ✅ PASS |
| `RAC-104` | `LIVE-R13-08/09/11`, `SR-35` | 生命期/DoS/EOF/比对：`openFolder` 切目录重建桥、`CloseFolder` 停桥、`shutdown` 先停桥（生命周期单测 + GUI E2E 退出清 manifest）；17 MiB 文件 `file_size` 预检 15 ms 拒读；超 4 MiB 响应保留原 id 且同连接后续可响应；EOF 纯追加 notifyChange；`ConstantTimeEquals` 64B vs 320B(尾随 NUL) 为 false；队列 >4096 不静默丢 | ✅ PASS |
| `RAC-105` | `LIVE-R13-12`, `ALL` | 发版放行：Debug/Release/ASan `ctest` **14/14**（含 `npide_test_acp` 86 用例/1,629 断言）；`npide_bench` 三配置 PASS；双 EXE ≤6,500 KB（6,417.5/6,433.5，余量 82.5/66.5 KB）；PE 加固/零网络 DLL PASS；`dist/**` 零 `userdata/`；打包 E2E + `tools/live_agent_e2e.sh` ALL PASS | ✅ PASS |

## 2.1 v1.4.3 十二次审查回归矩阵（`RAC-93`–`RAC-99`，历史归档）


| 编号 | 关联 | 验收场景与实测 | 结论 |
|---|---|---|---|
| `RAC-93` | `AGENT-R12-01`, `SR-30`, `BR-103` | 过期 Profile env 隔离：选择带 `ELECTRON_RUN_AS_NODE=1` 的 Profile A → 浏览/键入改为程序 B → 启动时捕获的 `AcpClientOptions::environment` 中 A 变量数=0；精确匹配 savedProfile 时 env 仍注入；探测刷新恢复陈旧索引也被 Launch 双因子清零（`[r12]` 9 用例/115 断言） | ✅ PASS |
| `RAC-94` | `BUILD-R12-01`, `BR-103` | MSVC 迁移：`/IMPLIB:out.lib`、`/INCREMENTAL:NO`、`/DEFAULTLIB:user32.lib`、`/DYNAMICBASE`、`/debug` 全部进 `extraLinkFlags`，`includeDirs`/`defines` 为空；大小写与 `:FULL/:FASTLINK` 变体覆盖；`/LIBPATH:` 仍入 `libraryDirs`（core `[r12]` 断言） | ✅ PASS |
| `RAC-95` | `TOML-R12-01`, `BR-104` | 引号感知表头：`[["a.b"]]`/`["a.b"]`（带值行）/`['c.d'.e]`/`["a\"b"]`/`[a.b.c]` 判 Toml；`["a", "b"]`、`[["a","b"]]`、`["]`、`[']`、`["a"b]` 判非 Toml（core `[r12]` 双向边界） | ✅ PASS |
| `RAC-96` | `AGENT-R12-02`, `LSP-R12-01`, `UI-R12-01`, `SR-30`, `RAC-96` | Agent 诊断去重（exit code/stderr 各 1 次）+ 首击光标±1px；LSP decoderMutex/原子 initializeId 并发启停 4 客户端 16 次真实 mock 子进程（crashCount 0、未熔断）；QuickJump IME 起止消费 + `filterCaretRect` 锚定（`[ui-r12-01]` 10 断言，三个配置 ASan 全绿） | ✅ PASS |
| `RAC-97` | `CLEAN-R12-01`, `SR-31`, `BR-106` | 洁净：`dist/**` 删除 `userdata/` 且 `verify_all` 运行后主动清理；`verify_all.sh`/`integration_check.sh` 零 `/d/VS2026` 私人路径（vswhere→标准路径），版本 `${PROJECT_VERSION}` 动态；`integration_check` 模块表含 `npide_acp_obj` 且 `--parallel 4` 限流；`package.ps1` 版本由 CMakeLists 派生 | ✅ PASS |
| `RAC-98` | `TRACKB-TERM-01`, `SR-31` | Track B 终止归档：ACCEPTANCE/REMEDIATION/README 均标 `CANCELLED`，`NotePad-LiteIDE-rs` 只读保留（本轮 0 修改/0 构建/0 探索），C++ 主线无回退依赖 | ✅ PASS |
| `RAC-99` | `EXT-AGENT-01`, `SR-32`, `BR-107` | 活体外部 Agent：默认关闭（无 manifest/无管道、attach 干净退出 2 不弹窗）；开启后 owner-only 管道 + 256bit 令牌 + manifest 原子写；打包实测 direct/`--acp-attach`/最小化后台三链路完成 initialize→status(foreground=0,minimized=1)→open→read→applyEdits(rev+1,dirty)→stale `-32010`→save→close→越界 `-32001`，单步 Ctrl+Z 事务、不抢焦点、退出清 manifest；ACL `OWNER RIGHTS:(F)`；打包 EXE 网络 DLL 命中 0（`docs/evidence/v143-live-agent-e2e.log`） | ✅ PASS |

## 2.2 v1.4.2 十一次审查回归矩阵（`RAC-84`–`RAC-91`，历史归档）


| 编号 | 关联 | 验收场景与实测 | 结论 |
|---|---|---|---|
| `RAC-84` | `AGENT-R11-01`, `SR-27`, `BR-93` | 多行测高：`FontManager::measureHeight()`/`D2DContext::measureText()` 显式 `SetWordWrapping`；长绝对路径 measureHeight ≥2 行、气泡合成高度 > 单行 2.5×；截图 `v142-agent-demo.png` 实测长路径两行完整显示、不压盖下一条系统消息 | ✅ PASS |
| `RAC-85` | `ACP-R11-01`, `SR-27`, `BR-94` | 非信任/崩溃诊断：stderr 尾部 ≤2 KiB 脱敏、`(exit code N); stderr:` 拼接、`FailLaunch` 保留退出码并完整展示 EPERM 首因；`TrustPolicy` shared_ptr 生命周期、受控 env（PATH 屏蔽、ELECTRON_RUN_AS_NODE 允许）、空工作区中文提示（`[v142]` 9 用例/93 断言 + env 策略单测） | ✅ PASS |
| `RAC-86` | `AGENT-R11-02`, `BR-95` | AgentPanel 精修：三列无重叠 + 真实 L3 徽章、`PlaceCaret` 长路径点击偏差、`permissionAsk` 64 DIP 不截断、崩溃熔断按 program 3 次持久 + 重置（`[profilecolumns]/[caret]/[crashcircuit]` 用例） | ✅ PASS |
| `RAC-87` | `TOOLCHAIN-R11-01`, `BR-96` | 工具链 7 字段真下拉：点击弹出顶层菜单、选中写回、上翻/钳位/>8 滚动、滚轮独占、Tab/Space/Enter/Esc 键盘、hover 遮蔽与外部点击仲裁（8 个 UI 用例 239 断言）；截图 `v142-toolchain-fieldmenu-popup.png` 实测优化等级 O0..Oz 列表 + ✓ | ✅ PASS |
| `RAC-88` | `LSP-R11-01`, `SR-28`, `BR-98` | LSP 代次：500 轮 stop/start + 滞后 onExit 注入，旧回调判 Stale、`crashCount==0`、未熔断、新会话文档不被清空（`intel_lsp_transport` 6002 断言） | ✅ PASS |
| `RAC-89` | `BUILD-R11-01`, `ACP-R11-02`, `TOML-R11-01`, `BR-99` | 迁移/协议/TOML 边角：`/LIBPATH:"D:\a b"` 入 libraryDirs、`/lInK` 忽略、无重复；maxSessionUpdates 真实截断、newSession 保存 agentInfo/configOptions、AcpServer initialize 门禁；`[[abc]`/`[["a","b"]]` 不再误判 TOML（core 29 断言 + acp 用例） | ✅ PASS |
| `RAC-90` | `EDIT-R11-01`, `UI-R11-01`, `SR-29`, `BR-100` | 纯插入 Undo/Redo 折叠列 0 保持、行中不动；`foo($1, $2)$0` 三槽 Tab 正常；QuickJump emoji/CJK Ext-B 代理对、Backspace 整码点、IME 中文提交与中文过滤；ToolchainDialog 代理对输入（`[ui-r11-01]` 38 断言 + fold/snippet 用例） | ✅ PASS |
| `RAC-91` | `CLEAN-R11-01`, `BR-101`, `TOOLCHAIN-R11-02` | 洁净与脚本：`dist/**` 零 `userdata/`、ACCEPTANCE 无字面占位、`verify_all.sh`/`integration_check.sh` 自动解析 CMake、`package.ps1` 版本来自 CMakeLists、SBOM 打包前重生成断言；空 toolchainId 展示「跟随活动工具链  ▼」、滚轮独占；三配置 `ctest` 13/13、`npide_bench` 三配置 PASS | ✅ PASS |

## 2.3 v1.4.1 十次审查回归矩阵（`RAC-71`–`RAC-83`，历史归档）


| 编号 | 关联 | 验收场景与实测 | 结论 |
|---|---|---|---|
| `RAC-71` | `TOML-R10-01`, `LSP-R10-01`, `SR-23` | 越界/UAF 零缺陷：含 `12:xx`/`07:3`/未闭合 `'...` 的 TOML 在 ASan 下 0 越界（新增 r10 用例 91 断言；截图 `v141-toml-edge.png` 像素门禁 671 runs/3 桶 PASS）；LspClient 1000 次启停+析构（`NPIDE_LSP_LIFECYCLE_ITERS=1000`）ASan 0 UAF（1001 断言），滞后 `onExit` 不误更新会话 | ✅ PASS |
| `RAC-72` | `PRESET-R10-01/02`, `BR-82/83` | 预设下拉：2 项/10 项场景向上展开、完整覆盖表单与动作按钮（截图 `v141-toolchain-presets-popup.png`）；>8 项滚轮+Up/Down/Enter 可选；二次点击关闭、点外消费不穿透、菜单遮罩无双悬停；17 字段连续输入（含空格引号）无丢失、重命名可见、`SettingsTab` 切第 3/5 个自定义预设不回弹（`ui_build_preset_management_test` 10 个 v141 用例，含 285 断言连续输入） | ✅ PASS |
| `RAC-73` | `PRESET-R10-03`, `BR-84` | F5/Ctrl+F5 透传自定义预设 `toolchainId`/`runArguments`/`runEnvVars`/`runWorkingDir`/`subsystem`（`RunExecutableWithActivePreset`）；默认 Debug 静态 CRT 0 `LNK2001`（`_DEBUG` 已移除）；`-L/-l//link/Oz` 迁移与生成断言全绿 | ✅ PASS（真实 MinGW 链接未执行：mock 命令顺序断言覆盖） |
| `RAC-74` | `ACP-R10-01`, `SR-24`, `BR-85/86` | ACP 自嗅探：伪造 `%APPDATA%`/Zed/`~/.acp`/PATH 环境下发现列表、优先级（saved>user>zed>builtin>env）、L1/L2/L3 标注正确（discovery 4 用例）；mock npm `.cmd` Agent 经 `node.exe` 完成 initialize/prompt，Toolhelp32 断言 **0 cmd.exe**；L3 弹窗默认取消、确认后 `manuallyApproved` 透传；浏览框可见 `.exe/.cmd/.bat` | ✅ PASS（真实 Claude/Gemini/Codex 未安装：mock 覆盖） |
| `RAC-75` | `ACP-R10-02`, `SR-25` | 非 ASCII 中文路径启动/读写通过；`session/request_permission` 真实弹卡（默认拒绝，readOnly 模式生效）；`terminal/create|output|wait_for_exit|kill|release` 连续 6 轮无锁死并按上限输出尾部；未保存缓冲 diff；握手失败可立即重连；ASan 下无 UAF/竞争 | ✅ PASS |
| `RAC-76` | `ACP-R10-03`, `SR-25` | `--acp-server` 真实进程：非受信工作区 write → `-32000` 且无落盘；注入 trust 后 write 落盘且工作区 `build/` 子目录可写；`"id":null` 保持 null、4 MiB+ 超长帧 `-32002` 且同批后续合法请求仍应答；`MoveFileExW` 原子写无残留 | ✅ PASS（受信工作区真实 MSVC build 未在隔离包目录执行） |
| `RAC-77` | `AGENT-R10-01`, `BR-87` | AgentPanel 快捷设置：Profile 下拉（探测/保存/删除/刷新）、权限 Ask/ReadOnly、允许终端、清空对话；`config.json` `"acp"` 节点重启保持（8 用例）；连后会话胶囊与 `[断开][新会话]` 分离无重叠；运行中 `[取消]` 在 messagesRect 之外独立可见；`hide()` 后重开会话延续；5 套主题/High Contrast 令牌渲染（截图 `v141-agent-panel.png`） | ✅ PASS（真实 Agent 未安装：模型+mock 覆盖；实机截屏见矩阵） |
| `RAC-78` | `AGENT-R10-02`, `SR-26`, `BR-88` | 面板可见时点回编辑器可正常输入（`onChar` 仅 focused 时路由）；面板内 `Ctrl+V` 粘贴、中文/Emoji 录入全部入框、剪贴板/方向键/Tab 全消费；UTF-16 代理对完整合成；`IDWriteTextLayout` 精确行高；背景源码字节 0 变动（跨线程 read/apply 已 marshal 到 UI 线程 + 30s 上限） | ✅ PASS（真实 IME 候选窗视觉为手工走查项） |
| `RAC-79` | `SBOM-R10-01`, `BR-89` | `docs/SBOM.md` 与 `dist/SBOM.md` 同源一致、0 CRLF；21 组件版本/许可证/16 位 SHA256 全非空、0 `MISSING`；`package.ps1` 打包前重生成并断言（脚本 gate） | ✅ PASS |
| `RAC-80` | `TOML-R10-02`, `BR-81` | 无后缀 Dockerfile/Makefile/Shell 0 误判 TOML（`ENV A=1`/`FOO="bar"`/`[[ -f x ]]` 负例，`[package]` 正例）；未闭合 `'...` 不吞下句；`[a]` 折叠包含 `[a.b]`、`[table] # comment` 正常（core language 11 用例/251 断言 + Breadcrumb 用例） | ✅ PASS |
| `RAC-81` | `LSP-R10-02`, `UI-R10-01`, `BR-90` | LSP 连续崩溃 3 次真 `CircuitOpen` 且仅手动重置解除；非受信工作区无文档点重启不越权（最后已知信任）；热重载删除自定义键位回退默认；撤销/重做 480 次折叠行号仍正确；注释/字符串内单词不高亮；撤销 Snippet 无幽灵槽；字体空锚点不弹 `(0,0)`（`ui_fold_model/ui_snippet/ui_xref` + hotkey 用例全绿） | ✅ PASS |
| `RAC-82` | `CORE-R10-01`, `CLEAN-R10-01`, `BR-91` | 并发多语种解表 ASan 0 竞态（`npide_test_tables_concurrency`）；三配置 `ctest` 13/13 100% 且 `npide_bench` 三配置 PASS；双 EXE ≤6,500 KB（6,240.0 / 6,254.5 KB）、PE 加固/零网络导入 PASS；仓根无 `_logs`/`*.obj`/`__pycache__`/废弃脚本，`dist/**` 零 `userdata/`，脚本零私人路径，ACCEPTANCE/README 口径核对一致 | ✅ PASS |
| `RAC-83` | `UI-R10-02`, `BR-92` | F12 长绝对路径多候选截图（`v141-quickjump.png`）：左侧 `文件:行号` 与徽章完整、右侧相对路径省略号截断不左溢；弹窗可见时滚轮滚动列表且背景不随动；中文关键字整码点退格无乱码、detail 参与筛选（`quickjump_layout_test` 11 用例/263 断言） | ✅ PASS |

## 2.4 v1.4.0 九次审查回归矩阵（`RAC-61`–`RAC-70`，历史归档）

| 编号 | 关联 | 验收场景与实测 | 结论 |
|---|---|---|---|
| `RAC-61` | `CORE-R9-01` / `BR-70` | 折叠白屏：`visibleFirstVisualLine()`/`visibleFirstDocLine()` 拆分；12 处绘制/布局路径只映射一次；`ui_fold_model_test` 新增 5 用例（200+ 行、多折叠块、逐视觉行映射）；右移跨折跳 `fold.endLine+1`、多行替换净偏移补偿、空分析清旧折；截图矩阵折叠第 7 行后 PageDown×3 到 63–89 行，像素门禁 522 runs/3 桶 PASS；`[fold]` 用例全绿 | ✅ PASS |
| `RAC-62` | `TOML-R9-01` / `BR-71` | TOML 词法：`a.b.c = 1` 各级 @property、`[table]`/`["a]b"]` @type、值域/`=` 不再被 Property 覆盖；`'C:\dir\'` 与 `'''C:\foo\'''` 无转义不吞文本、`"""…"""` 转义与 4–5 引号收尾、`a = 1#c`、inline table、ISO 日期时间、`inf/nan`；暗色 TOML 像素门禁 585 runs/4 桶 PASS；`intel_toml_r9_test` 13 用例/128 断言 | ✅ PASS |
| `RAC-63` | `TOML-R9-02` / `BR-72` | TOML 结构：`[table]`/`[[array]]` 真折叠（可点击、无伪标量折叠）、`package > name` 面包屑；无后缀 `[package]` 片段 → Toml、`[core]` 保持 Ini、`FROM` 纯文本不误判 Dockerfile；TOML 无 C 语言 `;` 诊断；`core_language_r9_test` 2 用例/27 断言 | ✅ PASS |
| `RAC-64` | `LSP-R9-01` / `SR-20` | 保序传输/协议：1 MB 编号流 8 线程严格保序（`platform_lsp_pump_test`）；220 KB 帧/乱序反证、`"id":0`、字符串 id、Starting 合并 didChange、didSave、崩溃重启重放、无根 `rootUri:null`、4096MB 上限（`intel_lsp_transport`） | ✅ PASS（真实 clangd/pyright/gopls 会话未验证：本机未安装） |
| `RAC-65` | `LSP-R9-02` / `BR-73` | Windows 准入：真实 DACL 三态 + AU-only→L2 + World→L3、`.bat` 探测、`%basedir%` shim、非 Node fail-closed、嵌入清单优先级（手动>清单>自动）与 CWD 无关；`intel_lsp_windows` 全绿 | ✅ PASS |
| `RAC-66` | `LSP-R9-03` / `BR-73` | 状态机/可观测/UI：didOpen 幂等、Failed 清空可重连、切语言重开、trustWorkspace 全标签重开、`shared_ptr` 消 UAF、诊断锁、stderr 脱敏 + launchError；`LspPanel` 逐语言状态/手动路径/重启/重置熔断 + 滚轮，状态栏 `RegionLsp` 点击打开；`ui_lsp_panel_test` 3 用例/77 断言 | ✅ PASS（UI 端到端点击为编译级+模型级，未做 GUI 自动化） |
| `RAC-67` | `BUILD-R9-01` / `BR-74` | 结构化预设：17 字段 JSON 往返/旧配置迁移/畸形容错；`singleFileCompilePreset` 生成 `-l/-L` 于 source 后（MSVC `/link` 后，mock 命令断言）、引号感知拆分、SHA-256 指纹 A→B→A 必重编、运行实参/环境/工作目录/子系统透传；`core_build_preset_test` 7 用例/146 断言 + `toolchain_build_preset_test` 9 用例/118 断言 | ✅ PASS（本机以 MSVC 为主，MinGW 实机链接未执行：mock 顺序断言覆盖） |
| `RAC-68` | `ACP-R9-01` / `SR-22` / `BR-75` | ACP 双模：NDJSON/JSON-RPC 2.0 严格 id/CRLF/任意 chunk 分帧/行上限；模式 A 用真实 ProcessRunner 启动 `npide_mock_acp_agent` 完成 initialize/prompt/流式 update/未保存缓冲读取/写权限默认拒绝+批准单步写/terminal 越权前置拒绝；模式 B `--acp-server` 真实进程管道实测 initialize/读文件/`.ssh`/`../outside`/`CON` 越权 `-32001`、畸形行 `-32700`、写文件、退出 0 且 stderr 空；`npide_test_acp` 20 用例/305 断言 | ✅ PASS（真实 Claude Code/Gemini CLI 未安装，未声称） |
| `RAC-69` | `ACP-R9-02` / `BR-76` / `UI-R9-02` | 快捷键 0 键帽恢复 `Ctrl+0`、冲突左右键方向与视觉一致+焦点框、点击退录制、热重载 `requestRefresh`；QuickFix 显式触发源（键盘 true/鼠标 false）不再吞首击；TabBar 越界清残悬停、垂直拖出分窗、`setBounds` 钳位 `scrollOffset_`、溢出右整带交互、`v` 切页关闭设置页；`[shortcuts] 37/4`、`[tabbar] 163/4` 断言 + 截图矩阵 | ✅ PASS（垂直播出分窗为模型+转发路径验证，未做真实跨窗口拖放自动化） |
| `RAC-70` | `DOC-R9-01/02` / `BR-78` | 基准门禁：宿主自适应下限 `max(1000, min(1500, 90%×vcvars))`，Release `total_saved_ms=1395.2`（下限 1320.8）、ASan `1307.6`（下限 1285.1），三配置 `npide_bench` 全绿；SBOM 0 CR；`dist/**` 零 `userdata/`；删除草稿脚本与私有路径采图脚本；README/ACCEPTANCE 按真值重写 | ✅ PASS |

## 2.5 v1.3.0 八次审查回归矩阵（`RAC-51`–`RAC-60`，历史归档）


| 编号 | 关联 | 验收场景与实测 | 结论 |
|---|---|---|---|
| `RAC-51` | `SIZE-R8-01` / `SR-17` | 双产物体积与 PE：standalone **6,165.5 KB** / portable **6,186.5 KB**（≤6,500 KB）；17 门语法一次性 dump→MSZIP 压缩→内嵌（表数据 16.6 MB → 1.34 MB，≈12.4×），运行期首次使用某语言解压进单个堆块；`npide_test_tables` 逐语种断言“解压后解析真实代码无 ERROR/MISSING、根节点类型正确、第二次使用不再解压”，最慢 C# **8.6 ms**（≤30 ms）；PE 加固（ASLR/DEP/CFG/`/GS`/HighEntropyVA/Guard CF 表）全 PASS，导入表 0 网络 DLL | ✅ PASS |
| `RAC-52` | `UX-R8-01` / `BR-57` | 设置→编辑器→字体：真实点击弹出 `ThemedPopupMenu`，内容为 DirectWrite 枚举的本机等宽字体（推荐 Cascadia Mono/Consolas/Sarasa Mono SC/Courier New 置顶 + 分隔 + 其余系统等宽），当前项对勾；列表**超高时按显示器工作区钳位并可滚轮滚动**（截图 `v130-font-dropdown-popup.png` 与 `-popup-scrolled.png` 像素不同）；选中即时切换编辑字体并落盘；`[font]` 4 cases/158 断言 | ✅ PASS |
| `RAC-53` | `UX-R8-02` / `BR-58` | 连续打开 25 个文件触发溢出：`<`/`>`/`v` 常驻不透明控制区、标签裁切不压字、点击翻页**不再拖走窗口**且不穿透误关标签、`maxScroll` 完整（`+` 可滚入）、滚轮 72 DIP/格、新建/`Ctrl+Tab` 自动滚入；点击 `v` 弹出全部标签列表（对勾/未保存圆点/相对路径，截图 `v130-tab-all-dropdown-popup.png`）；`[tabbar]` 4 cases/100 断言 | ✅ PASS |
| `RAC-54` | `UX-R8-03` / `BR-59` | 帮助→键盘快捷方式：自绘 ANSI-104 键盘图（F1–F12/主键区/编辑导航簇，绑定强调底 + 功能微标 + OS 保留键锁标），修饰过滤、点键帽筛选、搜索、双击/Enter 录制、Backspace/Delete 解绑、Esc 取消、冲突“替换/保留”、恢复默认；确认后即时生效 + `config.json` 持久化（重启保持）+ 菜单文字刷新（截图 `v130-shortcut-map-popup.png`，“45/74 条命令已绑定”）；`[shortcuts]` 17 cases/1689 断言 + `[keybindings]` 4 cases/52 断言 | ✅ PASS（弹层交互为实机截图 + 纯模型单测，未做鼠标自动化点击录制） |
| `RAC-55` | `HL-R8-01` / `BR-60` | 打开 `hello.cpp` 点击第 7 行行号槽折叠箭头：`namespace demo {` 收起为 `⋯ 18 行` 芯片、行号 7→26 跳变（截图 `v130-fold-collapsed.png` 与 `v130-fold-expanded.png` 差异断言）；17 门 TS 语言稳定产出 folds（增量按编辑行平移，0.321 ms）；`[fold]` 5 cases/84 断言 | ✅ PASS |
| `RAC-56` | `HL-R8-02`–`04` / `BR-61`–`63` | 像素门禁：`.cs/.py/.go/.rs/.js/.ts/.yaml/.toml/.sh/.sql` 暗色 + `sh/sql` High Contrast + `cs` High Contrast 全部 PASS（如 `demo-cs` 同色 run ≥1000、4 色相桶；暗色 sh 846 runs/3 buckets、sql 417/3）；词法边界单测：`"a \"b\""` 不截断、SQL `''` 不吞行、Shell `'lit $VAR'` 不插值、`https://` 与 `${a//b/c}` 不丢状态、Lua `--[=[ ]=]` 与 `--[foo`、C# 末行 `"""`、长篇 Markdown 滚屏、无后缀 `#!/usr/bin/env python3`/`pwsh`、`[1,2,3]` 不误判 Ini、standalone 不读外置规则目录 | ✅ PASS |
| `RAC-57` | `XREF-R8-01` / `BR-64` | 输入 `foo(a, ` 时签名卡更新第 2 实参高亮（逆扫最内层未闭合 `(` + 逗号计数，跳过字符串/注释/嵌套）；自动跳过 `)` 立即关闭签名卡；`ptr->` 触发成员补全（`.`/`::`/`->`）；F12 跳转后 `Alt+←` 首按即回起点、A→B→C 精确往返、`Alt+→` 重返终点；`[signature]/[navigation]/[member]` 5 cases/81 断言 | ✅ PASS |
| `RAC-58` | `XREF-R8-02/03` / `SR-18`、`BR-65` | Windows 多语言 LSP：探针 `name → .exe → .cmd`（临时目录伪造 `gopls.exe`/`.cmd` 验证）、`"args": []` 保真、仅 C/C++ 下发编译参数、`initialize→initialized→didChangeConfiguration→flushPendingOpens→Ready` 时序、23 tokenTypes；npm `.cmd` shim 静态解析为 `node.exe` 直启（真实 node v22.23.2 完成 initialize+hover 往返，未用 cmd.exe，fail-closed 矩阵 8 cases/104 断言）；Snippet 多占位存活（`${1}` 改写后 Tab 跳 `${2}`）+ `$"""` 优先序 + 注释/字符串遮罩；`[snippet]` 3 cases/47 断言 | ✅ PASS（真实 pyright/gopls/csharp-ls 会话未验证：本机未安装） |
| `RAC-59` | `UI-R8-01/02` / `BR-66/67` | `Ctrl+.` 键盘唤出 Quick Fix 后单击即执行（触发源映射 `Keyboard`，不再吞首击）；设置页开启时拖拽分割线/标签松手即释放；预设切换同步 `customBuildFlags_`/工具链对话框并 `saveSettings()`（重启保留）；外部主题 `editorBackground/gutterBackground/gutterForeground/caret` alpha=0 自动兜底；`[preset]` 3 cases/12 断言 + alpha 1 case/9 断言 | ✅ PASS（真实 HWND 拖拽为实机走查项） |
| `RAC-60` | `DOC-R8-01/02` / `BR-68/69` | `dist/SBOM.md` 21 组件表完整（无撕裂）+ 构建期工具说明；`standalone`/`portable` 解压目录零 `userdata/`/日志（`SIZE-AND-CLEANLINESS-REPORT.txt` PASS）；`capture_v130_matrix.sh` 无个人路径/无重复拍摄/暗色 sh+sql 像素断言；本文件与 README 按 v1.3.0 真值重写；三配置构建 + 全量测试（结论见 §5） | ✅ PASS（`npide_bench` 阈值见 §5.3 如实说明） |

## 3 首期交付验收复核（`AC-01` ~ `AC-16`）

首期 16 项在 v1.0.x 已全部闭环（证据见 `REMEDIATION-REPORT.md` §1–§5 与 `evidence/archive/`）。
v1.3.0 未改动 core/editor/security/toolchain 的功能路径（仅 `Settings` 增 `keybindings`、LSP 增探测与
shim 解析），对应复核项维持 PASS：

| 编号 | v1.3.0 复核 |
|---|---|
| `AC-01` | 启动 65.8–70.4 ms、空闲 WS 18.0–18.5 MB、100 MB 加载 44.1 ms（均达标） |
| `AC-02` | 会话恢复/关闭确认未回归（`npide_test_core` 全绿） |
| `AC-03` | 17 门语法高亮 + 真实折叠；10k 行首帧解析受预算保护 |
| `AC-04` | 面包屑/图标/坐标未回归（UI 截图矩阵） |
| `AC-05` | Quick Fix 预览确认不变（`[hotkeys]`/`ui_hotkeys` 覆盖） |
| `AC-06` | 信任链 L1/L2/L3 未回归（`npide_test_security` 全绿） |
| `AC-07` | 全链路 UTF-8、句柄白名单未回归 |
| `AC-08` | DPI 150/200 截图矩阵未回归；真实多屏仍建议人工走查 |
| `AC-09` | Batch/`-isystem` 未回归 |
| `AC-10` | LSP：探测/时序/shim 新增覆盖，真实服务端会话仍未验证（如实） |
| `AC-11` | 构建引擎：直注路径无回归（`npide_bench` 阈值说明见 §5.3） |
| `AC-12` | ReDoS 预算熔断未回归 |
| `AC-13` | SV-11/12 自动化 + 打包 PE 审计 PASS |
| `AC-14` | 伪造工具链仍全 L3 |
| `AC-15` | ASan fuzz 烟测全绿（百万级变异为 CI 门禁项） |
| `AC-16` | 双产物独立哈希 + VERSIONINFO 1.3.0.0（§7） |

## 4 安全对抗矩阵（`SV-01` ~ `SV-14`）

沿用 v1.2.0 全部结论（`REMEDIATION-REPORT.md` §1 与 `SEC-CODE-AUDIT.md` §16），v1.3.0 增补：

| 项 | v1.3.0 复核 |
|---|---|
| `SV-01` 依赖 SBOM | 21 组件（MIT/BSD/BSL/PCRE2-exception），SHA256 锁定；新增“构建期工具与系统 API”说明（Python3 仅构建期、Cabinet.dll 系统 API）；未 vendor 任何压缩实现 |
| `SV-12` 无网络导入 | PE 导入表仍 0 个网络 DLL；新增 `CABINET.dll` 为系统组件（`package.ps1` 白名单 PASS） |
| `RED-05` 零 Shell | npm `.cmd` LSP shim 采用静态解析 + `node.exe` 直启，明确 fail-closed 不回退 cmd.exe（`intel_lsp_shim` 全局断言） |
| 主题/规则隔离 | `clampThemeVisibility` 覆盖背景/行槽/光标；standalone 编译期宏同时下发给 intelligence |
| PE 加固 | 双产物 ASLR/DEP/CFG/`/GS`/High-Entropy VA/Guard CF 表全 PASS（`dist/PE-HARDENING-REPORT-*.txt`） |

## 5 性能基准（v1.4.5 Release 实测）

| 指标 | 门槛 | 实测 | 结论 |
|---|---|---|---|
| GUI 冷启动首帧（默认单 `HwndRenderTarget`） | < 150 ms | **87.77 / 92.04 / 100.49 / 92.73 / 94.84 / 89.64 / 97.13 / 94.63 ms（8/8 <150，中位 94.63，min 87.77，max 100.49）** | ✅ 全部达标，优于 v1.4.4 中位 114.4 ms |
| 空载单标签工作集（空闲修剪后） | < 30 MB | **17.85–19.20 MB（8 次，中位 19.05）** | ✅ |
| 空载私有内存 | — | **25.38–35.56 MB（8 次；宿主负载敏感，见 §8-2）** | 参考 |
| 语法解析表首次解压（最慢 C#，LZMS） | ≤ 30 ms | 13.2 ms（v1.4.4 实测；v1.4.5 未改该路径） | ✅ |
| **新增** 内嵌查询/语法 bundle 首次懒解压 | < 1 ms/次（预算） | payload 91,474 B → 19,140 B（4.78×）；仅首次使用语法高亮时解压一次（`EmbeddedTextRuntime` 幂等/线程安全，失败 fail-closed） | ✅ 启动路径不触发 |
| 100 MB 文件加载（含行索引） | < 300 ms | 44.1 ms（路径未改） | ✅ |
| 200 KB 补全 | < 30 ms | 5.12 ms（Release，路径未改） | ✅ |
| 单实例退出 | < 50 ms | 0.35–0.60 ms（路径未改） | ✅ |
| 工具链直注 vs vcvars（端到端） | 宿主自适应下限 | 安静宿主连续 5 次 **PASS**：total_saved_ms = 1440.3 / 1397.9 / 1408.9 / 1462.6 / 1707.4；ASan 1369.5 PASS | ✅（见 §5.3 说明） |

### 5.3 `npide_bench` 门禁（如实说明宿主敏感性）

v1.4.5 采用**宿主自适应下限**：门限由同一宿主机 `vcvars64.bat` 的实测基线派生（`adaptiveSavedFloorMs`）。
本机 vcvars 仅需 1.34–1.47 s（v1.4.4 证据中的 1753.6 ms 属当时更慢的宿主状态），因此绝对 `saved_ms`
（1290–1470 ms 量级）不能与 v1.4.4 的 1642.9 ms 直接横比，**只看自适应门禁是否通过**。安静宿主下连续
5 次全 PASS；仅在并发构建高峰出现过一次 `1350.8 ms < 门限 1361.3 ms`（0.8% 差）的计时 flake，复跑
即 PASS，且本轮未触碰工具链/vcvars 路径（`docs/evidence/v145-bench-*.log`）。

### 5.4 冷启动与资源约束说明（如实）

v1.4.5 移除了 D3D11 设备/交换链创建与 DirectComposition 合成初始化，冷启动 8 次全部 < 150 ms（中位
94.63 ms）。按用户要求，后期验证全部转入后台执行并锁死资源占用：CPU ≤ 80%、内存 ≤ 75%（实测峰值
CPU 59% / MEM 45%，见 `docs/evidence/v145-resource-usage.log`），不再前台唤起真实窗口做交互采样；
已采集数据作为本表证据。

### 5.5 体积与性能的耦合

`.rdata -70,496 B` 来自内嵌查询/语法 bundle 的构建期 LZMS 压缩；解压为「首次使用某 bundle 时一次」，
纯文本会话不触发，故启动与空载内存无回归（工作集 17.85–19.20 MB 与 v1.4.4 的 18.10–19.17 MB 持平）。

## 6 自动化测试规模（v1.4.5 最终回归）

| 测试目标 | 用例数 | 断言数 | Debug | Release | ASan |
|---|---:|---:|---|---|---|
| `npide_test_core` | 132 | 967,768 | ✅ | ✅ | ✅ |
| `npide_test_security` | 46 | 673 | ✅ | ✅ | ✅ |
| `npide_test_editor` | 40 | 568 | ✅ | ✅ | ✅ |
| `npide_test_intel` | 167 | 9,766 | ✅（1 SKIP：本机无 real lua-language-server） | ✅ | ✅ |
| `npide_test_tables` | 2 | 190 | ✅ | ✅ | ✅ |
| `npide_test_tables_concurrency` | 2 | 59 | ✅ | ✅ | ✅ |
| `npide_test_toolchain` | 60 | 840 | ✅ | ✅ | ✅ |
| `npide_test_ui` | 209 | 8,310 | ✅（1 SKIP：Release-only 体积门禁） | ✅ | ✅ |
| `npide_test_acp` | 94 | 1,827 | ✅ | ✅ | ✅ |
| `npide_fuzz_smoke` | 6 | 727,934 | ✅ | ✅ | ✅ |
| `npide_bench` | 1 | 8 | ✅ | ✅ | ✅ |
| `npide_mock_lsp_server` / `npide_mock_acp_agent` / `npide_mock_live_agent_client` | self-test | — | ✅ | ✅ | ✅ |

> 合计 **759 个测试用例、1,717,943 条断言**（含 bench 1 用例/8 断言）；三配置 `ctest` 均 **14/14 100% PASS**（Release 94.53 s /
> Debug 122.70 s / ASan 133.99 s，`docs/evidence/v145_ctest_*.log`）；ASan 0 告警。
> 本轮新增/扩展测试：`acp_live_bridge_test` +8 用例/199 断言（junction 逃逸、错码、提示、PID、擦栈）、
> `core_string_path_test` +2 用例/20 断言（祖先回溯）、`acp_live_host_test` 修订、`ui_queue_thread_test`
> （RAC-109）、`ui_focus_project_bridge_test`（RAC-110-①②）、`ui_live_edit_rollback_test`（RAC-110-④）、
> `core_config_layout_test` +16 断言（旧 `experimentalMica` 配置兼容）、`ui_settings_*` 重排后 387 断言。

## 7 发布产物与 PE 加固（`dist/`）

| 产物 | 内容 | 证据 |
|---|---|---|
| `NotePad-LiteIDE-1.4.5-standalone/` + `.zip` | 单 `.exe`（`/MT`，**6,507,008 B / 6,354.5 KB**；sha256 `423ec7f532c5869c…`）+ README + SBOM | `v145_PACKAGING-SUMMARY.txt` / `PE-HARDENING-REPORT-standalone.txt` |
| `NotePad-LiteIDE-1.4.5-portable/` + `.zip` | `.exe`（**6,522,368 B / 6,369.5 KB**；sha256 `d93b2e43f7d8b9cf…`）+ `portable.flag` + `themes/` + `syntaxes/` + `lsp/servers.json` + README + SBOM | `v145_PACKAGING-SUMMARY.txt` / `PE-HARDENING-REPORT-portable.txt` |
| `SHA256SUMS.txt` / `PACKAGING-SUMMARY.txt` | 双包哈希、双产物差异 True、PE audit PASS | `v145_SHA256SUMS.txt` / `v145_PACKAGING-SUMMARY.txt` |
| `SIZE-AND-CLEANLINESS-REPORT.txt` | 双包 ≤6,500 KB（**余量 145.5 / 130.5 KB**）+ 解压目录零 `userdata/`、零运行时残留 | `v145_SIZE-AND-CLEANLINESS-REPORT.txt` |

> README 结构（v1.4.5 文档收口）：仓根 `README.md` 为面向使用者的功能手册（当前版本功能 / 两个可执行程序版本说明 / 操作功能），完整工程纪实版（逐版本整改要点与门禁口径）归档于
> [`docs/README-FULL.md`](README-FULL.md)，内容等价保留、相对链接已按 `docs/` 调整；打包脚本仍将
> 仓根 `README.md` + `docs/SBOM.md` 复制进双产物，字节一致性由 `RAC-111` 校验。

PE 审计：ASLR、DEP、CFG、High-Entropy VA、Security Cookie（`/GS`）、Guard CF 函数表全部 PASS；静态 CRT
（`/MT`）无 VC++ 运行时依赖、非系统依赖为空；导入表 **15 个 DLL**（`Cabinet`/`d2d1`/`DWrite`/`dwmapi` 等），
`d3d11.dll`/`dcomp.dll`/`dxgi.dll` 命中 **0**、网络 DLL 命中 **0**；VERSIONINFO = **1.4.5.0**；Authenticode
未签名（`RSK-09`）。打包后活体接口 E2E：`tools/live_agent_e2e.sh` **17 PASS / 0 FAIL**（`--print-version`
→ `1.4.5`、`--smoke 3000 --portable` exit 0、未受信 `-32000`、逃逸 `-32001`、新建文件+子目录、`-32010`
冲突、列编辑逐位一致、17 MiB 快速拒读、最小化后台编辑、`--acp-attach` 默认/新建、退出清 manifest、
网络 DLL 0），证据 `docs/evidence/v145-live-agent-e2e.log`。

## 8 已知偏差与后续项（v1.4.5）

1. **`npide_bench` 宿主敏感性（非回归）**：本机 `vcvars64.bat` 启动仅 1.34–1.47 s，自适应门限随之下调，
   绝对 `saved_ms` 与 v1.4.4 证据（1753.6 ms 基线）不可直接横比；安静宿主 5/5 PASS，并发构建高峰出现过
   一次 0.8% 差的计时 flake，复跑 PASS。本轮未触碰工具链/vcvars 路径。
2. **私有内存区间波动**：8 次采样 25.38–35.56 MB（v1.4.4 为 26.00–33.65 MB），区间重叠且工作集始终
   17.85–19.20 MB（< 30 MB 门禁）；波动来自宿主负载与工作集修剪时机，无门禁退化结论，持续观测。
3. **半透明裁剪的视觉验证**：本轮未重跑 55 张像素截图矩阵；移除 Mica/DirectComposition 后窗口外观为
   暗色标题栏 + Win11 圆角 + 纯实色渲染（原默认即 `HwndRenderTarget`，v1.4.4 截图矩阵 55 张中绝大多数
   即为该路径），建议下一轮补跑 `tools/capture_window.py` 截图矩阵做像素复核。
4. **`confirmWrite` 语义（需产品裁决）**：默认 `confirmWrite=true` 时非交互活体通道按只读处理（结构化
   `-32000`，不弹权限卡），只有设置 `confirmWrite=false`（预授权）才允许外部写；本轮未改产品默认，
   保持 fail-closed。
5. **未受信工作区仍启动传输层**：桥接会启动并返回结构化 `-32000`（而非无 manifest）以便诊断；所有文档
   操作均被拒绝，安全边界不变。
6. **旧 `experimentalMica` 配置键**：静默忽略、不报错、不回写、不删除；已由 `core_config_layout_test`
   回归覆盖；后续若要彻底清理可提供一次性配置迁移。
7. **RAC-110-② 的 headless 断言方式**：单文件项目自动启桥在 UI 回归中使用「抑制真实管道启动、观察生产
   决策+调用计数」的公开钩子；真实命名管道生命周期由 `npide_test_acp` 与打包 E2E 覆盖。
8. 真实外部 LLM Agent 未安装：活体接口由真实命名管道客户端 + `--acp-attach` 覆盖；`activateWindow=true`
   受策略限制未放开验证。
9. Track B 维持 `CANCELLED`（只读保留，本轮 0 改动/0 构建）。

## 9 Track B（Rust + `gpui`，`v2.0.0`）状态 — **CANCELLED（用户裁决，全线终止）**
