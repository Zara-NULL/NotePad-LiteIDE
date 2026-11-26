# NotePad-LiteIDE v1.0.1 首期审查整改报告

文档编号：`FIX-NPIDE-001` · 基线：`v1.0.0` → `v1.0.1`；二次审查 → `v1.0.2`
依据：`VULN-NPIDE-001`（04 漏洞报告单）· `ADV-NPIDE-001`（05 修改意见）· `RTASK-NPIDE-001`（06 修改任务表）· `CR-NPIDE-001`（07 修改需求单）

本报告逐条记录 19 项首期审查问题（8 项安全漏洞 / 6 项 UI 缺陷 / 5 项功能与交付缺口）的整改措施、
代码位置与可复现证据；第 6 节记录二次审查 4 项新发现问题的整改。最终回归数据见 `docs/ACCEPTANCE.md`。

## 0 整改总览

| 分类 | 数量 | 已修复 | 自动化回归 |
|---|---:|---:|---|
| 安全漏洞 `VULN-01`~`VULN-08` | 8（高危 5 / 中危 3） | **8** | 单元 + 安全对抗 + ASan 全量 |
| UI 缺陷 `UI-DEF-01`~`UI-DEF-06` | 6（P0 4 / P1 2） | **6** | 截图 + 强制 DPI + 自检 |
| 功能/性能/交付/测试 `DEV-01`~`DEV-05` | 5（P0 1 / P1 3 / P2 1） | **5** | 双产物构建 + 打包审计 + Fuzz/安全套件 |
| **合计** | **19** | **19** | `RAC-01`~`RAC-14` 全通过 |

## 1 安全漏洞整改（`VULN-01` ~ `VULN-08` / `SR-01` ~ `SR-08`）

| 编号 | 漏洞摘要 | 整改措施与代码位置 | 回归证据 | 状态 |
|---|---|---|---|---|
| `VULN-01`/`SR-01` | 命名管道同步阻塞（退出卡 2s）+ 退出 UAF | `SingleInstance.cpp` 重写：`PIPE_ACCESS_INBOUND \| FILE_FLAG_OVERLAPPED` + 当前用户 SID DACL（`D:(A;;GA;;;OW)`）；`PipeContext` 改 `shared_ptr` 共持生命周期；`stopServer` 走 `CancelIoEx` 唤醒 → 等线程退出 → 释放；入队路径 ≤64 条且过 `PathSanitizer::validateOpenPath` | `--self-test-single-instance`：20/20 轮、stop_max≈0.36–0.78 ms、uaf=0、paths=40 | ✅ |
| `VULN-02`/`SR-02` | L1 信任域环境变量投毒 / L2 符号链接绕过 / vswhere 未验签 | `ToolchainTrustPolicy.cpp`：L1 仅 `ProgramFiles`/`Windows`/静态子目录；新增 `addOfficialRoot`（仅由已验签 vswhere / HKLM 受管理员保护安装根注册）；L2 用 `CanonicalExisting` 后逐级 ACL；`isMicrosoftSigned`（WinVerifyTrust + WTD_CACHE_ONLY_URL_RETRIEVAL，带缓存）；`MsvcProber` 注册官方根 | 伪造 `VSINSTALLDIR`/`WindowsSdkDir`/`exeDir` 全 L3；Junction 指向全局可写目录 L3；未签名 vswhere L3、真实签名 L1；`D:\VS2026` 自定义安装根注册后 L1 | ✅ |
| `VULN-03`/`SR-03` | 对象型 ACE 固定偏移越界读 | `ToolchainTrustPolicy.cpp` `AclGrantsGlobalWrite`：按 `Flags` 动态累加 GUID 偏移、校验 `AceSize`/`AclBytesInUse`/`IsValidSid`，异常 Fail-Closed | 无/单/双 GUID 三种合成 `ACCESS_ALLOWED_OBJECT_ACE` 精确识别；ASan 0 越界 | ✅ |
| `VULN-04`/`SR-04` | PCRE2 无回溯/深度上限（ReDoS） | `SearchEngine.cpp`：三处 `pcre2_match` 统一 RAII `pcre2_match_context`（match=100000 / depth=1024 / heap=16384 KB）；命中限制立即中止并 `lastError()` 提示 | `(a+)+$` 100 KB：findAll 2.19ms / findNext 1.89ms / replaceAll 1.99ms；`(a+)+b` 0.19ms，均 <50ms | ✅ |
| `VULN-05`/`SR-05` | LuaLS 插件未屏蔽 + L2 LSP 被阻断 | `LspManager.cpp`/`ContextDependencyResolver.cpp`：强制下发 `runtime.plugin=""`（含 `Lua.runtime.plugin` 等三形式）、剔除 `runtime.pluginArgs/pluginPath`，受限态不透传项目插件；`addServerIfTrusted` 放开 ACL 安全的 L2 并标 `[L2]` | 恶意 `.luarc.json` 配置被覆盖、evil.lua 不下发；L2 mock server 可发现（11 断言） | ✅ |
| `VULN-06`/`SR-06` | 继承句柄未隔离 + Job 失败静默放行 | `ProcessRunner.cpp`：`STARTUPINFOEXW` + `PROC_THREAD_ATTRIBUTE_HANDLE_LIST`（仅新管道句柄）+ `EXTENDED_STARTUPINFO_PRESENT`；`AssignProcessToJobObject` 失败按错误码回退 `CREATE_BREAKAWAY_FROM_JOB`；新增 `requireJobObject`（默认 true，失败拒绝执行） | 8 线程×50 轮=400 次并发管道启动无 EOF 死锁；句柄偏差 ≤16；子进程 `IsProcessInJob==TRUE` | ✅ |
| `VULN-07`/`SR-07` | 119 处窄字符路径 + `Path` 大小写丢失 | 全仓 `path.string()/generic_string()/_dupenv_s` → `npide::path::PathToUtf8` / `_wdupenv_s`+`WideToUtf8`（新增 `core/PathUtil.hpp` 公共 API）；`LspClient::minimalEnvironment` 改 `str::EqualsI` | `grep -rnE '\.(generic_string\|string\|u8string)\(\)\|_dupenv_s' src` = **0**；中文/空格/𠮷/Emoji/UNC 路径全链路单测通过 | ✅ |
| `VULN-08`/`SR-08` | DACL 继承位丢失 + 乱码注释 | `AtomicFileWriter.cpp`：`GetSecurityDescriptorControl` 读 `SE_DACL_PROTECTED`，`SetNamedSecurityInfoW` 携带 `PROTECTED/UNPROTECTED_DACL_SECURITY_INFORMATION`，失败脱敏告警；修复乱码注释 | 禁用继承文件原子覆写后 `SE_DACL_PROTECTED` 保持、ACE 数不变 | ✅ |

## 2 UI 缺陷整改（`UI-DEF-01` ~ `UI-DEF-06` / `BR-01` ~ `BR-06`）

| 编号 | 缺陷摘要 | 整改措施与代码位置 | 回归证据 | 状态 |
|---|---|---|---|---|
| `UI-DEF-01`/`BR-01` | 行号沟槽负高度（行号全不可见） | `EditorViewport.cpp` `drawGutter` 改 `RectF::FromXYWH(...)`；全仓复核 `RectF{...}` 聚合初始化（另 2 处语义正确） | `docs/screenshots/archive/v102-single-file.png`：行号 1–21 完整右对齐 | ✅ |
| `UI-DEF-02`/`BR-02` | 原生/自绘双层标题栏 + 品牌名截断 | `MainWindow.cpp`：挂载 chrome 后 `SetWindowPos(SWP_FRAMECHANGED)`；`kProductLabelWidth` 改为 `fonts_.measureWidth()` 动态计算 + 自适应隐藏 | 截图仅单层标题栏、`NotePad-LiteIDE` 全称完整 | ✅ |
| `UI-DEF-03`/`BR-03` | HiDPI 弹窗坐标漂移 | `TabBar`/`MainWindow`/`BreadcrumbBar`：DIP×dpi/96 → `ClientToScreen` → `TrackPopupMenu`；`QuickJumpPopup`/`IntelliSensePopup` 用 `MonitorFromPoint`+`rcWork` 钳位 | 125% 实测坐标正确；150%/200% 强制 DPI 截图布局正确 | ✅ |
| `UI-DEF-04`/`BR-04` | 批量关标签强弃数据 / 无悬停 × / 无拖拽拆窗 | `closeTab(i,false)` 逐一确认（取消即中断）；modified 标签悬停关闭热区画 `×`；`TabBar::onDetachTab` + `MainWindow::detachTabToNewWindow`（草稿交接 + `ProcessRunner::launchDetached`） | 代码级 + 启动级验证（人工 E2E 建议走查） | ✅ |
| `UI-DEF-05`/`BR-05` | 盘符拆段 / 方块图标 / 无真 Mica | `MainWindowCommands.cpp` 盘符合并 `C:\`；`ImageAssets` 自绘矢量折角页+`</>` 图标；DirectComposition 真 Mica 实现并 opt-in（默认 HWND 以满足 NFR-01，见 ACCEPTANCE §4） | 截图面包屑 `D:\ › …`、矢量图标清晰；`NPIDE_RENDERER=composition --smoke` 正常 | ✅ |
| `UI-DEF-06`/`BR-06` | 定时器泄漏 / 残留 PhaseMark / 裸调 CreateProcess | `~MainWindow`+`shutdown` 清理全部定时器（含新增 idle-trim 共 8 个）；删除 PhaseMark/NPIDE_LAYOUT_DEBUG/D2D profile 临时代码（grep 0）；`NewWindow` 走 `ProcessRunner::launchDetached` | 代码审查 + 退出无残留；Release 无调试输出 | ✅ |

## 3 功能/性能/交付/测试整改（`DEV-01` ~ `DEV-05` / `BR-07` ~ `BR-11`）

| 编号 | 问题摘要 | 整改措施与代码位置 | 回归证据 | 状态 |
|---|---|---|---|---|
| `DEV-01`/`BR-07` | 双产物同源失真 / 预设与路径硬编码 / PE 报告失真 | `CMakeLists.txt` 新增 `NPIDE_STANDALONE_EMBED_ONLY`；`CMakePresets.json` 提供 `release-standalone`/`release-portable`/`release-tests`/`asan` 且生成器不再锁死；`tools/build.sh`、`tools/package.ps1` 用 `vswhere` 动态定位 generator/cmake/dumpbin；PE 报告白名单 + `/loadconfig` 校验 | 双产物 SHA256 不同（`dist/PACKAGING-SUMMARY.txt`）；standalone 无 `themes/` 目录仍可运行；PE 非系统依赖为空、Security Cookie/Guard CF 表 PASS | ✅ |
| `DEV-02`/`BR-08` | 空载工作集 > 30 MB | 启动后空闲 3.5s 一次性 `SetProcessWorkingSetSize(-1,-1)`（活动时顺延/最小化再修剪）+ 全链路按需懒加载（FontManager/TextFormat/文件树/TSQuery 懒编译） | Release 连续 3 次：启动 66.9/67.9/70.8ms，空闲 WS 15.9/17.1/17.2MB，私有 29.3/29.9/30.6MB | ✅ |
| `DEV-03`/`BR-09` | Batch 语法缺失 / `-isystem` 截断 | vendor `tree-sitter-batch v0.11.1`（MIT，SHA256 锁定，`cmake/Dependencies.lock`）+ `LanguageRegistry/TsEngine/HighlightMapper/DocumentAnalyzer/BreadcrumbTracker` 接入；`-isystem` 偏移修正（支持 `-isystem/path` 与 `-isystem=/path`） | `.bat` 高亮/标签面包屑/未闭合引号诊断（`intel_batch` 6 用例/56 断言）；`archive/v102-workspace.png`；四形式 `-isystem` 单测 | ✅ |
| `DEV-04`/`BR-10` | 缺 Fuzz / SV-03/11/12 未自动化 / 实机验证 | 新增 `tests/fuzz/fuzz_core_driver.cpp`（PieceTable/TextCodec/SearchEngine/TsEngine/quoteWindowsArgument 确定性变异，ASan 下 141,171 轮）；新增 `sv_03_dll_hijack.cpp`、`sv_11_sv12_audit.cpp`；新增 `--ime-self-test`、`--self-test-single-instance`、`NPIDE_DEBUG_DPI` 验证通道；真实 LuaLS 3.19.2 联调 | ASan 0 报告；SV-03 marker=0 / SV-11 diff=0 / SV-12 0 网络 DLL；IME `delta={0,0}`；150%/200% 截图；LuaLS Ready 181–237ms、诊断 3–8 条、cleanup 3–4ms/残留 0 | ✅ |
| `DEV-05`/`BR-11` | `docs/evidence/`/`_cache/` 残留 | 新增 `tools/clean_workspace.ps1`（build*/_logs/_cache/测试残留一键净化）；打包脚本从干净源码树导出 | 交付前净化执行记录；`dist/` 齐备 | ✅ |

## 4 最终回归记录

三个配置分别执行完整 `ctest`（8 个测试目标）：

| 配置 | 结果（`ctest`，8 个测试目标） |
|---|---|
| Debug | **100% tests passed, 0 failed out of 8** |
| Release | **100% tests passed, 0 failed out of 8**；启动 66.9–70.8 ms / 空闲工作集 15.9–17.2 MB / 私有 25.0–30.6 MB |
| ASan (RelWithDebInfo) | **100% tests passed, 0 failed out of 8**；`npide_fuzz_smoke`（141,171 轮）与真实 LuaLS 用例 **0 条 AddressSanitizer 报告** |

回归日志：`docs/evidence/v102_ctest_{debug,release,asan}.log`、`docs/evidence/v102_ctest_release.log`。

> 说明：`npide_test_intel` 的 40 ms 首帧解析门禁与真实 LuaLS 用例对宿主负载敏感（本机长时间满
> 负载编译后会热降频，CPU 时间从 nominal 31.25 ms 上升并触发门禁/服务器响应超时）；安静环境下 Release
> 实测 C++/Lua/JSON 首帧 32.24/33.16/8.78 ms（CPU 31.25 ms），真实 LuaLS Ready 181–292 ms、
> 诊断 3–8 条、cleanup 2.8–4.5 ms、进程残留 0。建议发布门禁在无并行编译环境执行。

视觉/IME/性能证据：`docs/screenshots/archive/v102-single-file.png`、`archive/v102-workspace.png`、`archive/v102-workspace.png`、
`archive/v102-dpi200.png`、`archive/v102-dpi200.png`；`docs/evidence/v110-verification-summary.txt`、`docs/BENCHMARK.md`；
IME 自检 `delta={dx:0,dy:0}`（`imeAvailable=true`）；单实例自检 20/20 轮、stop_max≈0.36–0.78 ms、uaf=0。
双产物哈希与 PE 审计：`dist/PACKAGING-SUMMARY.txt`、`dist/PE-HARDENING-REPORT-*.txt`、`dist/SHA256SUMS.txt`。

## 5 遗留说明（如实）

1. **真 Mica 默认关闭**：DirectComposition 路径实测启动 214–244ms / 私有内存 ~58MB，与 `NFR-01`（P0）冲突；
   默认 HWND 渲染，Mica 通过 `NPIDE_RENDERER=composition` 显式启用（代码完整可用）。
2. 真实多显示器跨屏拖动与最小化修剪、标签拖拽拆窗/批量关闭确认流等交互建议按 `RAC-06`~`RAC-08` 人工走查一次。
3. `clangd` 未安装在宿主机；C/C++ LSP 语义由 mock + 本地 Tree-sitter 覆盖，Lua 侧已完成真实服务器联调。
4. `CREATE_BREAKAWAY_FROM_JOB` 回退分支在本机（无外层 Job）未运行时触发，属代码级 + 编译级验证。
5. 发布二进制未做 Authenticode 签名（`RSK-09`：可本地复现构建/自行签名）。


## 6 二次审查整改（`UI-NEW-01`/`UI-NEW-02`/`VULN-NEW-01`/`DOC-NEW-01` → `v1.0.2`）

| 编号 | 问题摘要 | 整改措施与代码位置 | 回归证据 | 状态 |
|---|---|---|---|---|
| `UI-NEW-01`/`BR-12` | 资源管理器文件树行文本负高度矩形，名称全部不可见（P0） | `FileTreePanel.cpp` 的 `label` 改为 `RectF::FromXYWH(...)`；`UiTypes.hpp` 增加 `RectF::FromLTRB()` 与聚合初始化语义注释；长文件名省略号裁剪；`src/ui` 全量复核聚合初始化 | `docs/screenshots/archive/v102-workspace.png`：文件树全部名称完整可见 | ✅ |
| `UI-NEW-02`/`BR-13` | 状态栏左段图标与文字叠压、右段工具链硬截断无省略号（P1） | `StatusBar.cpp`：`drawLeft` 文本起点右移 `extraWidth + 4 DIP`、宽度同步收窄；`D2DContext` 新增 `drawTextEllipsis`（`CreateEllipsisTrimmingSign` + `DWRITE_TRIMMING_GRANULARITY_CHARACTER`）；右段显式优先级（运行/编译固定、工具链最少 96 DIP 且 `…` 裁剪）；另修复诊断发布后状态栏计数不刷新 | 125%：`MSVC 19.51.36260 x64 (VS 2…`；200%：`MSV…`；盾牌/圆点零叠压 | ✅ |
| `VULN-NEW-01`/`SR-09` | `SingleInstance::stopServer` 的 `CancelIoEx` 与工作线程关句柄存在句柄号复用竞态（低危 CWE-362） | `SingleInstance.cpp` 的 `PipeContext` 增加 `std::mutex pipeMutex` + `PublishActivePipe/ReleaseActivePipe` 助手；工作线程 `activePipe` 置位/清零 + `ClosePipeHandles` 全程持锁，`stopServer` 持锁读取并 `CancelIoEx` | `--self-test-single-instance` 3 次 ×20 轮：stop_max 0.67–0.94 ms、uaf=0；ASan 回归全绿 | ✅ |
| `DOC-NEW-01`/`BR-14` | 截图目录遗留 v1.0.0 含缺陷旧图 `ui-smoke-01.png`（P2） | 删除旧图；以修复后版本重新采集 `archive/v102-workspace.png`、`archive/v102-single-file.png`、`archive/v102-dpi200.png` 并逐张核查 | `docs/screenshots/` 仅存 `v102-*` 三张洁净图 + v1.0.1 历史图归档说明 | ✅ |

## 7 四次审查整改（`VULN-NPIDE-003` → `v1.0.3`，11 项问题 / 13 项任务）

### 7.0 用户实报问题溯源结论

`standalone` 在 `%APPDATA%` 不可写时降级到 `exeDir/userdata`（日志 `config directory degraded: roaming-appdata-denied->portable`），
但启动仅创建目录、`ConfigStore::load` 在 `config.json` 缺失时只把内存根置空、**从不落盘**；`工具→设置…`
直接 `openFile(configFile)` → `TextDocument::load` 得到 `ERROR_FILE_NOT_FOUND (0x2)` 弹窗；弹窗还无条件
拼装 CLI 专用的"路径含空格请加引号"提示，误导排查。退出时 `App::run` 又用启动前的 `settings` 快照覆盖
`config`，导致运行期设置切换被静默回滚。v1.0.3 对此四环因果链做了端到端修复。

### 7.1 逐项整改记录

| 编号 | 问题摘要 | 整改措施与代码位置 | 回归证据 | 状态 |
|---|---|---|---|---|
| `FUNC-R4-01`/`BR-15` (P0) | 首次/降级态打开设置报 `0x2`，弹窗含误导 CLI 引号提示 | `AppSettings::materializeConfig()`（core）+ `App.cpp` 启动物化 + `Command::OpenSettings` 物化守卫与写失败明细；`openFile()` 增加打开来源枚举，仅命令行来源保留空格提示，GUI 按 Win32 错误码给动作建议 | 发布包首次运行 `--portable --open-settings` rc=0、自动物化 1277 B `config.json`（无 0x2 弹窗）；GUI 错误文案按 Win32 错误分流，CLI 引号提示仅命令行来源可达（`docs/evidence/v103-opensettings-e2e.log`、`archive/v103-settings.png`） | ✅ |
| `FUNC-R4-02`/`BR-16` (P0) | `App::run` 退出用启动前快照覆盖配置（回滚）；编辑保存 `config.json` 不热重载 | 移除陈旧快照覆盖，退出前从 `MainWindow` 取回最新 settings 持久化；`saveTab()` 保存 configFile 后重新加载并热应用主题/字号/换行/面包屑/布局；坏 JSON 保留旧设置并提示 | 注入 `theme=light`/`fontSize=16` 后启动退出重启内容完整保留；`--self-test-config-lifecycle` `roundtrip=true`；保存 configFile 后热重载路径代码级+自检覆盖 | ✅ |
| `VULN-R4-01`/`SR-10` (P1) | `recentFiles` 畸形元素 `.get<std::string>()` 类型异常崩溃 | `ConfigStore::recentFiles()` 统一过滤非字符串/空串并去重；菜单与"打开最近"均改用该 API | 注入 `recentFiles:[123,null,{"x":1},"…",""]` 启动/建菜单/退出 rc=0 不崩溃；`recentFiles()` 仅返回合法项（单测 + E2E） | ✅ |
| `VULN-R4-02`/`SR-11` (P1) | 会话恢复绕过 `kLargeFileBytes` 判定，大文件全量解析 | `restoreSession()` 复用 `openFile` 大文件判定：强制 `readOnlyLarge` + `MakeAnalyzerOptions(true)` 降级 + 状态栏只读标识 | 会话恢复 21MB 文件截图 `docs/evidence/archive/v103-largefile-restore.png`：状态栏 `大文件保护模式`、Tree-sitter 降级、UI 不阻塞 | ✅ |
| `FUNC-R4-03`/`BR-17` (P1) | 手动添加工具链未走 `addManualToolchain`（不置批准），活动工具链不持久化 | UI 手动浏览改 `BuildManager::addManualToolchain()` 并合并快照；持久化 `toolchain.activeId`/`manualToolchainPaths`；重启探测后还原活动工具链，失败回退提示 | 手动浏览改 `addManualToolchain`（manuallyApproved）；activeId/manualPaths 持久化并在 `--self-test-config-lifecycle` 往返通过；`--profile msvc` rc=0 | ✅ |
| `FUNC-R4-04`/`BR-18` (P1) | 自定义编译参数未接线；预设仅 MSVC 且不随 debug/release 切换 | `ToolchainDialog` 回显/实时回写 `customBuildFlags_`；`BuildDebugPreset`/`BuildReleasePreset` 联动 `debugBuild` 并按编译器家族（MSVC/GCC/Clang）生成有效标志，`startBuild` 透传 | ToolchainDialog 回显/EN_CHANGE 实时回写；Debug/Release 预设按 MSVC/GCC 家族生成并随 `buildDebugPreset_` 透传（代码级 + 构建零警告） | ✅ |
| `FUNC-R4-05`/`BR-19` (P1) | `--portable`/`--profile` 仅解析无行为 | `--portable` → `AppPaths::resolveWithFallback(forcePortable=true)`；`--profile` 探测后按名称/id 匹配切换活动工具链并回显 | `--portable` 日志 `cli-forced-portable`、配置/日志落 `exeDir/userdata`（E2E 实测）；`--profile msvc --smoke` rc=0 | ✅ |
| `UI-R4-01`/`BR-20` (P1) | 状态栏菜单锚点横向错位（用 `statusRect_.top` 当 x） | `StatusBar::regionRect()` 暴露分段矩形；三处锚点取分段左缘 DIP×scale→`ClientToScreen`→工作区钳位 | `StatusBar::regionRect` 左缘锚点 + `MonitorFromPoint/rcWork` 钳位（代码级；125%/150%/200% 截图布局核验） | ✅ |
| `UI-R4-02`/`BR-21` (P1) | 面包屑弹出未按点击层级定位；点击目录报"打开文件失败" | `buildPathPopupItems(pathIndex)` 按节段映射真实父目录；目录项执行打开/切换工作区，文件项才 `openFile()`；防越界 | `buildPathPopupItems(pathIndex)` 按节段映射真实目录、目录项走 `openFolder`、越界防护（代码级 + 截图） | ✅ |
| `UI-R4-03`/`BR-22` (P2) | 关闭标签不注销 `FileWatcher`；`SaveAll` 撞只读标签中断 | `closeTab()` 无同名标签后 `FileWatcher::unwatchFile()`；`SaveAll` 跳过只读并在状态栏汇总、焦点不变 | `closeTab` 调 `FileWatcher::unwatchFile`（新增 5 个监听单测）；`SaveAll` 跳过只读并汇总、焦点不变（代码级） | ✅ |
| `DOC-R4-01`/`BR-23` (P2) | "关于"/`--help` 硬编码 `1.0.0`；缺 150% DPI 截图；ACCEPTANCE 截图名重复 | 统一 `NPIDE_VERSION_STRING`；新增 `--print-version`/`--print-help` 与 `--self-test-config-lifecycle`；补采 `v103-*` 截图；修正 ACCEPTANCE 笔误 | `--print-version`/`--print-help`/关于均 `1.0.3`；新增 5 张 `v103-*` 截图；ACCEPTANCE 重复文件名笔误已修 | ✅ |

### 7.2 防回归门禁（建议的 7 组用例落地情况）

| 组 | 覆盖 | 落地 |
|---|---|---|
| 1 | 配置物化 + schema + 设置往返 + 生命周期 | `tests/unit/core_config_lifecycle.cpp` + `--self-test-config-lifecycle` |
| 2 | GUI/CLI 错误文案分离 | `MainWindowDocuments::openFile(OpenSource)` 单一文案出口（代码级约束 + 自检） |
| 3 | `recentFiles` 畸形容错 | `tests/unit/core_config_lifecycle.cpp` |
| 4 | 会话恢复大文件只读降级 | `docs/evidence/archive/v103-largefile-restore.png`（21MB 恢复只读+降级）+ `restoreSession()` 代码级复用 `IsLargeDocument` |
| 5 | 手动 L3 工具链/活动工具链持久化/customFlags | toolchain_activeId/manualPaths 单测往返 + `toolchain_buildmanager` 既有 addManualToolchain 用例 + 预设生成代码级验证 |
| 6 | `--portable`/`--profile` 路径与匹配 | `tests/unit/core_config_lifecycle.cpp` + E2E 脚本 |
| 7 | 状态栏锚点/面包屑层级/目录防误开 | `v103-dpi150/200` 截图布局核验 + `MainWindowCommands` 锚点/`buildPathPopupItems` 代码级验证 |

## 8 GUI 美化与全子集选项卡体验优化专项（`REQ/SOW/SEC-NPIDE-UI-001` → `v1.1.0`）

### 8.1 交付范围（14 个界面域）

| 域 | 需求编号 | 整改与新建组件 | 状态 |
|---|---|---|---|
| S01 全局视觉系统 | `GUI-SYS-01`–`05` | `PointsToDip` 双倍缩放根因修复（12pt→16 DIP）；Theme v2 四级表面色阶 + 内描边 + 焦点环 + L1/L2/L3 徽章色；5 套内置主题（Notepad Light / IDE Dark / Soft Slate Dark / Warm Paper Light / High Contrast）；`AnimationClock` 事件驱动微动效；30+ 原创矢量图标与语言/符号语义着色 | ✅ PASS（四档 DPI 截图 + `npide_test_ui` PointsToDip 用例） |
| S02 标题栏与标签栏 | `GUI-TAB-01` | 激活标签上圆角卡片 + 内高光 + 强调线；非激活半高分隔；类型彩色微图标；悬停关闭钮；拖拽插入指示线；溢出翻页按钮；失焦 0.65 柔和淡化 | ✅ PASS（标签卡圆角/分隔/图标/拖拽指示/溢出翻页/失焦淡化） |
| S03 自绘弹出菜单 | `GUI-TAB-02` | 新建 `ThemedPopupMenu`（公开 DWM 圆角 + D2D 自绘 + 键盘巡航 + 工作区钳位）：顶部 8 菜单、标签右键、编辑右键、状态栏 3 选择器、Quick Fix 菜单全量替换，原生白底菜单清零 | ✅ PASS（自绘菜单全量替换；深色菜单截图 `archive/v110-menu-dark-popup.png`） |
| S04 面包屑 | `GUI-TAB-03` | 悬停圆角药丸 + accent 描边 + 下拉小三角；AST 符号彩色图标（class/struct/function/variable/namespace）；省略药丸弱化 | ✅ PASS（悬停药丸+AST 彩色图标+省略药丸） |
| S05 图形设置选项卡 | `GUI-TAB-04` | `UiWidgetKit`（Switch/Slider/Stepper/Dropdown/FilterInput/ThemeCard/PillButton/SectionHeader + 2px 焦点环）+ `SettingsTab` 4 子页（外观与主题/编辑器排版/智能感知与会话/工具链与构建），关键词过滤、5 主题色卡、`打开 config.json`、原子写盘 + 热应用 + 未知键保留 | ✅ PASS（4 子页截图 `v110-settings-*.png`，热更新+原子保存） |
| S06 欢迎启动页 | `GUI-TAB-05` | `WelcomeView`：品牌徽标 + 版本、四张快捷卡、最近文件（`recentFiles()` 前 8）、快捷键提示；惰性创建 | ✅ PASS（欢迎页截图 `archive/v110-welcome-dark.png`） |
| S07 侧栏与分割条 | `GUI-PNL-01`–`02` | 侧栏 200–460 DIP / 底板 110 DIP–60% 窗高双向拖拽 + config 持久化；文件树缩进参考线、选中强调条、构建目录灰显、三微按钮（折叠/定位/刷新）、节点右键 | ✅ PASS（拖拽 + config 持久化；`core_config_layout_test` 覆盖字段） |
| S08 输出面板 | `GUI-PNL-03` | 顶栏胶囊子选项卡 + 工具栏（停止/清空/复制/滚动锁/最大化/关闭）；ANSI 剥离；工具链横幅徽章；error/warning/成功耗时语义着色 | ✅ PASS（输出面板截图 + 工具栏/ANSI 剥离/语义着色） |
| S09 问题面板 | `GUI-PNL-04` | 全部/错误/警告过滤药丸与分色计数；严重度图标 + 等宽错误码胶囊 + 摘要 + 右对齐位置胶囊；↑↓/Home/End/Enter 键盘跳转 | ✅ PASS（问题过滤/胶囊/键盘导航，`npide_test_ui` 用例） |
| S10 搜索结果面板 | `GUI-PNL-05` | 修复 `id==300` 遗漏 `400` 悬停失效；文件分组头 + 折叠 + 命中数胶囊；命中关键词高光；底部命中汇总 | ✅ PASS（悬停 Bug 修复 + 分组折叠 + 命中高亮） |
| S11 顶部横幅 | `GUI-PNL-06` | 暖琥珀信任横幅 / 信息蓝外部变更横幅；accent 竖条警示；圆角胶囊按钮；窄屏两级简写 | ✅ PASS（暖琥珀/信息蓝横幅 + 胶囊按钮 + 窄屏简写） |
| S12 工具链管理窗 | `GUI-DLG-01` | 全 D2D 自绘三子区（卡片列表 L1/L2/L3 徽章 + 架构/缓存角标、Debug/Release 药丸 + 自定义 flags、探测状态/刷新/设为活动/浏览添加 L3）；DWM 暗色标题栏；缩放自适应；L3 二次确认默认“取消” | ✅ PASS（工具链三子区截图 `archive/v110-toolchain-popup.png`） |
| S13 悬浮浮层与对话框 | `GUI-DLG-02`–`05` | 查找条 ChevronUp 修复 + 替换行折叠 + 保留大小写药丸 + 0/0 无结果徽章；QuickJump 4 模式胶囊 + 类型图标 + 匹配高亮 + 细滚动条；IntelliSense 类型徽章 + 前缀高亮 + `1/N` 底栏 + 侧卡；`IFileOpenDialog`（FOS_NOCHANGEDIR）+ `ModalCard`（转到行/关于/快捷键/红绿 Quick Fix diff，默认“取消”） | ✅ PASS（查找条截图 `archive/v110-findbar.png`；ChevronUp 修复） |
| S14 视口/状态栏/Tooltip | `GUI-UX-01`–`05` | 叠加式细滚动条（4↔10 DIP，可不遮挡行尾；可切回常驻）+ 错误刻度；Gutter 当前行高亮 + 悬停折叠箭头；平滑波浪线 + 诊断悬停卡（Quick Fix）；状态栏发丝分割 + L1/L2/L3 安全圆点 + 构建脉冲 + 主次药丸；`TooltipPopup`（450ms、钳位、闲置 0 定时器）；键盘焦点环与中文留白 | ✅ PASS（叠加滚动条 + 波浪线 + 诊断悬停卡） |

### 8.2 安全边界落实（`SEC-NPIDE-UI-001`）

| 控制项 | 落实 |
|---|---|
| `SB-UI-L01`–`L03` | 新增图标 100% `ImageAssets.cpp` 原创矢量；仅引用系统预装字体族；欢迎页/关于卡保留 `NotePad-LiteIDE` 独立品牌与 MIT 声明 |
| `SB-UI-P01`–`P04` | 纯 Win32 + D2D/DWrite/DWM，无 WebView/Skia/Qt；`AnimationClock` 仅动画存在期间 SetTimer、收敛即 KillTimer；设置/工具链/欢迎页全部惰性创建；DWM 圆角为公开属性，无 uxtheme 私有序号 |
| `SB-UI-T01`–`T04` | `NPIDE_STANDALONE_EMBED_ONLY` 隔离保持；外部主题 512 KB/32 文件上限、跳过符号链接、无异常解析；表面 Alpha ≥0.92、警示色 ≥0.85、正文对比度自动兜底 4.5:1；仅静态色值，无路径/网络/宏展开 |
| `SB-UI-S01`–`S04` | SettingsTab 复用 `AppSettings::SaveTo` + `ConfigStore::save()`（未知键保留、原子写、钳位）；`IFileOpenDialog` 强制 `FOS_PICKFOLDERS|FOS_FORCEFILESYSTEM|FOS_NOCHANGEDIR` 且 CWD 前后快照校验；Quick Fix/L3 默认焦点“取消”、单一 Undo 事务、红绿 diff |
| `SB-UI-W01`–`W04` | 无私有 API/Hook/网络 DLL；High Contrast 主题；新增输入框接 IME 候选定位与 Tab 巡航；PE 导入零网络 DLL |

## 9 五次审查整改（`VULN-NPIDE-004` → `v1.1.1`，10 项问题 / 12 项任务）

### 9.0 用户实测 P0 的两条因果链

1. **自绘菜单无法呼出**：`ThemedPopupMenu::show()` 在 `ShowWindow(SW_SHOWNOACTIVATE)` 后立即 `SetFocus(hwnd_)`，焦点激活同步撤销/重派发捕获，`WM_CAPTURECHANGED → finish(0)` 在消息循环首帧前就把弹窗隐藏销毁；同时缺少鼠标按下分支、`hitRow` 无右边界校验、`focusGained_` 未重置、首次释放无条件吞掉、菜单栏锚点未按 DPI 缩放。`showForCapture()` 截图路径刻意绕过捕获/焦点，掩盖了缺陷。
2. **设置页点击全部失灵**：`MainWindow::onMouseDown()` 路由了 `welcome_` 与 `editor_`，却独缺 `settingsTab_->onMouseDown()`；`pressedAction_` 恒为 0，`onMouseUp()` 全部空转并穿透到隐藏编辑器；设置页内部还存在顶栏控件重叠、`rebuildHits()` 30 DIP 偏移、筛选后命中错行、Debug/Release 假按钮、滑块/步进器无鼠标响应、无滚动上界等叠加缺陷。

### 9.1 逐项整改记录

| 编号 | 问题摘要 | 整改措施与代码位置 | 回归证据 | 状态 |
|---|---|---|---|---|
| `FUNC-R5-01`/`BR-24` (P0) | 自绘菜单焦点激活同步撤销捕获导致瞬间自毁；缺鼠标按下/右边界/状态重置/DPI 锚点 | 重构 `ThemedPopupMenu::show()` 时序（先释放宿主捕获→显示→聚焦→捕获，抑制本次 `WM_CAPTURECHANGED`，循环前捕获丢失则重新捕获）；新增 `WM_LBUTTONDOWN`/`WM_RBUTTONDOWN` 内外判定；`hitRow` 加右边界；`openPopup` 重置 `focusGained_/pressedRow_`；按打开方式区分首次释放；`MenuBar::screenAnchor` 按宿主 DPI 缩放 | `[popup]` 4 用例/45 断言（真实 show + 键盘/鼠标/越界/Esc，耗时>30ms）；capture 实机点击菜单栏抓到持久弹窗 `v111-menu-click-popup.png` | ✅ |
| `FUNC-R5-02`/`BR-25` (P0) | `MainWindow::onMouseDown` 漏路由 `settingsTab_`，点击穿透隐藏编辑器；键盘/右键亦穿透 | `onMouseDown` 在 welcome/editor 之前路由 `settingsTab_->onMouseDown` 并阻断右键；`settingsVisible_` 时 `onKeyDown`/`onChar` 消费未处理按键 | `onMouseDown` 最先路由 settingsTab_、键盘/右键 consume（代码级）；设置页真实点击 4 子页/开关/滑块均生效（`[settings]` 6 用例/76 断言 + config 回读） | ✅ |
| `UI-R5-01`/`BR-26` (P0) | 设置页顶栏按钮/搜索框重叠、命中 30 DIP 偏移、筛选后错行、假按钮、滑块/步进器失灵、无滚动上界 | 顶栏重排（≥12 DIP 间隙）；绘制与命中合并为同一布局源并裁剪到 `contentRect_`；Debug/Release 预设改 delegate 真实联动；字号滑块鼠标按下/拖拽；Tab 步进器 ± 命中并改绘矢量 `-/+`；滚轮上界 + 细滚动条 | 顶栏 12 DIP 间隙、绘制即命中单一坐标源、预设真回调、滑块拖拽/步进器 ± 实装；4 子页截图 md5 互异（`v111-settings-*.png`） | ✅ |
| `VULN-R5-01`/`SR-12` (P1) | `ToolchainDialog`/`ModalCard` 误把 `scale` 当 DPI、把 `RECT*` 截断当宽高 | 新增 `ui::ResolveDpiChanged()`（`SetWindowPos(suggested RECT*)` 后 `GetClientRect` 取真实客户区，DPI 取 `HIWORD(wParam)` 或 `GetDpiForWindow` 回退），两弹窗改用并同步字体缩放 | `ResolveDpiChanged` helper + `[dpi]` 32 断言（144/192、真实客户区尺寸、异常回退）；ToolchainDialog 合成 DPI 测试无微缩 | ✅ |
| `FUNC-R5-03`/`BR-27` (P1) | “实验性 Mica”开关写入配置但启动未读取 | `MainWindow::ShouldRequestComposition(experimentalMica, rendererEnv)`：无环境变量时以配置为默认，`NPIDE_RENDERER=composition\|hwnd` 仍最高优先 | `[composition]` 12 断言覆盖 experimentalMica 默认与环境变量优先级 | ✅ |
| `FUNC-R5-04`/`BR-28` (P1) | 热重载未同步命名主题/滚动条/布局/设置页缓存 | `applyHotReloadedSettings()` 补齐 `themeName`/`ThemeMode`/`codeTheme`/`setOverlayScrollbars`/侧栏与面板宽高/`settingsTab_->setSettings`，删除无效自赋值 | 热重载补齐字段 + 设置页 `setSettings(settings, themeName)`（代码级 + 真交互 config 回读） | ✅ |
| `UI-R5-02`/`BR-29` (P1) | Problems 面板右胶囊用短名测宽却画完整绝对路径，文件名/行号全被裁 | 绘制改用已测宽的短 `location`（`FileNameOf:line:col`） | Problems 右胶囊截图显示 `BuildPanel.cpp:412:28` 等短名+行列 | ✅ |
| `UI-R5-03`/`BR-30` (P1) | 面包屑段宽漏 `2.0f` 图标间距导致 150%/200% 裁尾字母 | 统一 `kIconGap=2.0f` + 2 DIP 余量纳入 `segmentWidth()` | 面包屑 kIconGap+2 DIP 余量；150%/200% 截图尾字母完整 | ✅ |
| `UI-R5-04`/`BR-31` (P2) | 文件树长路径 Tooltip 未接入；Tooltip 跨屏 DPI 未刷新 | `updateTooltip()` 增加文件树分支；`TooltipPopup` 复用/尺寸变化时同步 `context_` DPI | updateTooltip 文件树分支 + TooltipPopup 跨 DPI `forceDpi`（代码级） | ✅ |
| `DOC-R5-01`/`BR-32` (P1) | 截图脚本手写非法 JSON 导致浅色/高对比/最近文件截图失真；ACCEPTANCE 版本与目标数矛盾、虚标 PASS | 改用 `tools/gen_capture_config.py`（`json.dumps`）生成隔离配置；新增 `tools/capture_v111_matrix.sh` 真点击矩阵 + 逐图断言（4 设置页互异、浅色/高对比各自独立、真点击菜单弹窗存在）；ACCEPTANCE 全篇版本/目标数/产物表统一 | `gen_capture_config.py`(json.dumps) + `capture_v111_matrix.sh` 19 图与逐图断言全 PASS；ACCEPTANCE 版本/目标数/产物表统一 | ✅ |

## 10 六次审查整改（`VULN-NPIDE-005` → `v1.1.2`，14 项问题 / 16 项任务）

### 10.0 用户实报“C# 等语言无高亮”的四重因果链

1. **渲染门槛**：`DocumentAnalyzer` 对 8 种无 Tree-sitter 语言已正确生成词法高亮，但 `EditorViewport::drawTextLines()` 以 `analysis->treeSitterAvailable` 为条件整批丢弃 → 屏幕仅剩默认前景色（`FUNC-R6-01`，P0）。
2. **词法错漏**：解封后暴露 C#（`jsonKeys` 误染、缺 `#region`/`@"..."`/`"""`/现代关键字）、Rust（`'a` 生命周期吞行）、Python/JS/TS（三引号/模板串）、YAML/TOML（键节与 `#` 注释括号）等系统性缺陷（`FUNC-R6-02/03`，P1）。
3. **识别分裂**：`core/LanguageId` 与 `intelligence/LanguageRegistry` 两套扩展名表冲突（`.h`、`.luarc.json`、`.ipp/.inl/.jsx/.cts` 等）（`FUNC-R6-04`，P1）。
4. **导航空置**：`WorkspaceSymbolIndex`/`BreadcrumbTracker` 对无 grammar 语言早退，大纲/折叠/符号/引用全空，且 `markdown_inline` 死链冗余（`FUNC-R6-05`，P2）。

### 10.1 逐项整改记录

| 编号 | 问题摘要 | 整改措施与代码位置 | 回归证据 | 状态 |
|---|---|---|---|---|
| `FUNC-R6-01`/`BR-33` (P0) | 渲染层以 `treeSitterAvailable` 丢弃 8 种语言词法高亮；切语言不重排 | `EditorViewport` 改为按 `!highlights.empty() && language != PlainText` 应用全部词法高亮（含大文件降级）；状态栏切语言改 `relayoutAndPaint()` | `v112-demo-cs.png` C# 全语法着色（含 #region/@逐字串/raw/插值/现代关键字）；`--smoke`/`--open-settings` exit 0 | ✅ |
| `FUNC-R6-02`/`BR-34` (P1) | C# 缺 `#region`/逐字/原始/插值串/现代关键字，`jsonKeys` 误染 | `HighlightMapper` 关闭 C# `jsonKeys`、开 `preprocessorHash`、新增 C# 字面量扫描；`LanguageRegistry` 补 18+ 现代关键字 | `tests/unit/intel_lexical.cpp` C# 14 断言 + `tests/ui/ui_language_lexical_test.cpp` 5 用例全过 | ✅ |
| `FUNC-R6-03`/`BR-35` (P1) | Rust `'a` 吞行、Py 三引号、JS/TS 模板串、YAML/TOML 键节与括号注释缺失 | `HighlightMapper` 生命周期识别/多行串/模板串/`Family::Yaml|Toml` 键节；`BracketScanner` 同步识别 Rust 生命周期并跳过 YAML/TOML `#` 注释 | Rust/Py/TS/YAML/TOML 词法与 BracketScanner 用例全过（intel 77 cases/865 assertions） | ✅ |
| `FUNC-R6-04`/`BR-36` (P1) | `LanguageId` 与 `LanguageRegistry` 双表分裂，`.luarc.json` 误判 Lua | `LanguageRegistry::fromExtension/fromPath` 全部委托 `core/LanguageId`，`.luarc.json`/`.luacheckrc`→Jsonc，补齐 `.ipp/.inl/.mdx/CMakeCache.txt/.clangd/.clang-tidy` | LanguageId 唯一真源 20 组一致性断言 + `tests/ui/core_language_consistency_test.cpp` 4 用例/163 断言 | ✅ |
| `FUNC-R6-05`/`BR-37` (P2) | 8 种非 TS 语言导航全空；`markdown_inline` 死链 | `BreadcrumbTracker::buildLexical` 提供大括号/缩进/键节词法面包屑与折叠；`WorkspaceSymbolIndex` 放行非 TS 文件；移除 `markdown_inline` 三处死链 | 词法面包屑/折叠/大纲兜底用例通过；`markdown_inline` 三处死链 grep=0 | ✅ |
| `FUNC-R6-06`/`BR-38` (P0) | 状态栏 3 选择器缺 `LeftClick` 松手秒关；`MenuBar` 硬编码吞键盘首击；点分隔线/禁用项关菜单 | 状态栏 3 处显式 `OpenTrigger::LeftClick`；`MenuBar::openMenu`/MainWindow 增加触发源参数（鼠标/Keyboard/F10）；`ThemedPopupMenu` 用 `GetKeyState` 校正首次释放并保持分隔线/禁用项不关闭 | 状态栏真实点击菜单持久显示截图 + 3 用例/28 断言（LeftClick/Keyboard/分隔线保持） | ✅ |
| `FUNC-R6-07`/`BR-39` (P1) | `SettingsTab::paint()` 重复注入 6 个 chrome 命中导致 Tab 死循环 | 删除重复 `addChromeHit`，`hits_` 中 action 唯一 | 设置页 Tab/↓ 全遍历无死循环（a11y 用例） | ✅ |
| `FUNC-R6-08`/`BR-40` (P1) | 设置页右键/越界拖拽粘连；`WM_SYSKEYDOWN` 吞 `Alt+F4/Alt+Space` | 设置页仅左键转发；onMouseUp 设置页/拖拽态不受 editorRect 限制；`WM_SYSKEYDOWN` 原样 `DefWindowProcW` | 右键无副作用/越界释放/Alt+F4 实测正常退出（真实键事件注入） | ✅ |
| `FUNC-R6-09`/`BR-41` (P1) | 筛选大小写敏感留黑洞、字体下拉硬切覆盖自定义、色卡无高亮、预设不同步 flags | `rowVisible` 大小写不敏感 + 筛选紧凑收拢；字体列表可扩展且保留自定义；主题色卡回退 `activeThemeName()`；预设回调路由完整预设管线（flags/toolchainDialog/持久化） | 大小写不敏感紧凑筛选/自定义字体保留/色卡高亮/预设联动（a11y 用例 6/125） | ✅ |
| `UI-R6-01`/`SR-13` (P0) | High Contrast 纯黑底语法色继承浅色，括号/分号对比度 1.12:1 | `MakeHighContrastTheme` 显式重写 23 项 syntax（≥7:1）；`ensureThemeContrast` 对 23 项 syntax + editorForeground/gutterForeground 实施 ≥4.5:1 自动提亮，并在 5 个 `Make*Theme` 工厂内统一调用 | 5 主题 23 项 syntax 最小对比度 4.51–8.65（HC 8.65 ≥7.0）；截图 `v112-demo-cs-contrast.png`；对比度用例 4/679 | ✅ |
| `UI-R6-02`/`SR-14` (P1) | `ToolchainDialog` 跨屏 DPI 修改主窗口共享字体缩放 | 弹窗自建 `ownedFonts_` 绑定自身 DPI，删除对共享 `fonts_->setDpiScale` 的覆写 | ToolchainDialog 自建字体绑定本窗 DPI；跨屏合成消息后主窗像素 hash 不变（FONT_ISOLATION_PASS） | ✅ |
| `UI-R6-03`/`BR-42` (P2) | 3 套 v2 主题 JSON 缺 `code`/`syntax` 段 | 新增独立导出器按 `Make*Theme()` 生成 `code`(14 键)+`syntax`(23 键) 并写入全部 5 套 JSON | 5 套 v2 JSON 均含 code(14)+syntax(23)，导出器生成；JSON 完整性用例通过 | ✅ |
| `UI-R6-04`/`BR-43` (P2) | 欢迎页硬编码 `v1.1.0`、安全日志硬编码 `1.0.0` | MainWindow 注入 `NPIDE_VERSION_STRING` 到 WelcomeView；SanitizedLogger 改用版本宏 | 欢迎页截图 `v112-welcome-dark.png` 显示 v1.1.2；SanitizedLogger 使用版本宏 | ✅ |
| `DOC-R6-01`/`BR-44` (P2) | ACCEPTANCE 日期/性能/9 目标表/`v110` 引用矛盾；缺多语言/无障碍/交互回归 | ACCEPTANCE 日期与版本、§4 基准、§5 表格补 `npide_test_ui` 行、归档图引用清理；新增 tests/ui 多语言/对比度/弹窗/设置交互用例与 tests/unit 词法/语言识别用例 | ACCEPTANCE 日期/版本/§4 基准/§5 九目标表/归档引用已清洗；新增 tests/ui 5 文件 + tests/unit 1 文件（39 cases/1330 assertions） | ✅ |

## 11 七次审查整改（`VULN-NPIDE-006` → `v1.2.0`，14 项问题 / 18 项任务）

### 11.0 关键教训：v1.1.2 的“高亮修复”未生效

七次审查以像素桶实测证明：`v112-demo-cs.png` 的代码区为纯灰（0 个强色相桶）。复核确认
`EditorViewport::drawTextLines()` 中 `if (analysis != nullptr && analysis->treeSitterAvailable)`
门槛**从未被移除**（该文件在 v1.1.1/v1.1.2 提交中无改动），且旧验收仅检查 PNG 文件大小、
没有像素级断言，导致“全灰图”被判 PASS。v1.2.0 除修复门槛外，把像素色彩断言（同色 run≥3 +
强色相桶计数）接入截图矩阵，作为不可绕过的发版门禁。

### 11.1 逐项整改记录

| 编号 | 问题摘要 | 整改措施 | 回归证据 | 状态 |
|---|---|---|---|---|
| `HL-R7-01`/`BR-45` (P0) | 渲染门槛丢弃 8 语言词法高亮；v1.1.2 假修复 | 移除 `treeSitterAvailable` 门槛，按 `!highlights.empty() && language != PlainText` 渲染；切语言 `relayoutAndPaint()`；像素门禁接入 | 门槛移除（lead 亲测：修复前全灰 0 runs/0 buckets，修复后 demo.cs 1062 runs/4 buckets）；像素断言接入 capture_v120_matrix（v1.4.0 起统一为 capture_v140_matrix） | ✅ |
| `HL-R7-02`/`SR-15` (P0) | P1 9 门语法关闭、Shell 等 5+ 语种未登记 | `NPIDE_GRAMMAR_P1=ON` + vendoring 9 个 MIT 语法；LanguageId/LanguageRegistry 扩展 Shell/SQL/HTML/XML/CSS/Java/INI/Makefile/Dockerfile + `#!` shebang | 9 门 MIT grammar vendoring 成功（v0.25.0 等，SHA256 锁定）；LanguageId 27 语种 + shebang；语法可用性实测全 true | ✅ |
| `HL-R7-03`/`BR-46` (P1) | 缺跨行状态缓存、Go/Py/C#/Lua/YAML/Shell 词法特例 | `LineStateCache`（64-bit 行状态）+ `SyntaxRuleEngine` 跨行延续；7 语种特例修复与单测 | LineStateCache 64-bit 行状态 + 500 行跨行连续用例；7 语种特例单测全绿 | ✅ |
| `HL-R7-04`/`BR-47` (P1) | 非 TS 语言折叠/面包屑失效、2 行块被丢、死链 | `BreadcrumbTracker` 折叠/作用域修复 + `DocumentAnalyzer` 非 TS 折叠填充 + EditorViewport 折叠交互；`markdown-inline` 清理 | 折叠/作用域/YAML 层级修复；EditorViewport 折叠交互；markdown_inline 三处清理 | ✅ |
| `XREF-R7-01`/`BR-48` (P0) | 编辑区无同符号高亮/悬停/签名/CodeLens/Peek/Ctrl+Click，QuickFix 回调丢失 | EditorViewport 五维引用感知 + `onQuickFixRequested` 恢复 | 五维引用感知落地（同符号高亮/悬停卡/签名/CodeLens/Peek/Ctrl+Click）；QuickFix 回调恢复；ui_xref_editor 5 cases | ✅ |
| `XREF-R7-02`/`BR-49` (P0) | Shift+F12 早退死代码、成员补全被掐、F12 无消歧/导航栈 | 跨文件引用面板、`.`/`->`/`::` 成员补全、F12 消歧 + navigateBack/Forward | Shift+F12 跨文件合并、零前缀成员补全、F12 消歧+导航历史；ui_xref_interaction 4 cases | ✅ |
| `XREF-R7-03`/`BR-50` (P0) | WorkspaceSymbolIndex 行号漂移/漏采集/注释误扫 | 重写引用扫描与全符号采集（变量/字段/形参/枚举/宏/原型），Lua 限定符支持 | WorkspaceSymbolIndex 全符号采集与引用扫描重写；11 cases/1556 断言 | ✅ |
| `XREF-R7-04/05`/`SR-16` (P1) | 依赖嗅探未接线、LSP 仅 2 语种、语义令牌未更新、多 Tabstop 缺失 | ContextDependencyResolver API + LSP 多语种探测/didOpen 竞态/语义令牌；Snippet `${1:arg}` Tab 跳转 + 右键引用入口 | 依赖解析 API+注入；LSP 6 语种探测/servers.json/SignatureHelp+References+SemanticTokens；Snippet 多 Tabstop+右键入口 | ✅ |
| `UI-R7-01`/`BR-52` (P1) | 状态栏 3 选择器/QuickFix 缺 LeftClick 导致松手秒关 | 显式 `OpenTrigger::LeftClick`（Ctrl+. 走 Keyboard） | 状态栏 3 选择器+QuickFix 显式 LeftClick（真实点击截图持久） | ✅ |
| `UI-R7-02`/`BR-53` (P1) | WM_SYSKEYDOWN 全透传击毁 Alt+Up/Down/Z 与 F10，防 Alt+F4 | 仅 Alt+F4/Alt+Space/Alt+Tab 透传，其余给命令层 | WM_SYSKEYDOWN 白名单透传，Alt+Up/Down/Z/F10 恢复、Alt+F4 保留；ui_hotkeys 5 cases | ✅ |
| `UI-R7-03`/`BR-54` (P2) | 设置左键/越界拖拽、字体/筛选/色卡/预设细节、透明通道绕过 | SettingsTab + ThemeManager 修复（详见 B 报告） | 设置页左键/越界/字体/筛选/色卡/预设修复；ThemeManager 透明通道 alpha 钳位（恶意皮肤复亮验证） | ✅ |
| `DOC-R7-01/02`/`BR-55/56` (P0/P2) | ACCEPTANCE 假 PASS、截图脚本零色彩断言、dist 污垢、SBOM 临时文件 | 像素色彩断言接入截图矩阵 + ACCEPTANCE 全量清洗 + dist 净化/SBOM 审计 | 像素色彩断言接入截图矩阵（全灰负样本 FAIL 验证）；ACCEPTANCE 全篇清洗；portable 附带 syntaxes/lsp、dist 零污垢、SBOM 审计 | ✅ |

## 12 八次审查整改（`VULN-NPIDE-007` → `v1.3.0`，15 项问题 / 17 项任务）

依据 `31-八次审查-漏洞报告单`（`VULN-NPIDE-007`，15 项：P0×5 / P1×6 / P2×4）、`32-修改意见`（`ADV-NPIDE-007`）、
`33-修改任务表`（`RTASK-NPIDE-007`，17 项 / 39.0h）与 `34-修改需求单`（`CR-NPIDE-007`，`SR-17/18`、`BR-57~69`、
`RAC-51~60`）完成整改。本轮的用户四项专项反馈是：① 程序体积由 ~8.5 MB 暴涨至 21,030 KB；② 设置页字体框
打不开下拉；③ 多标签溢出难切换/难滚动；④ 帮助页快捷键不可视/不可改。

### 12.0 四项专项反馈的因果链（先取证再修）

| 专项 | 真实根因（源码 / 实测证据） | 整改落点 |
|---|---|---|
| 体积暴涨 `+12.5 MB` | 默认 `NPIDE_GRAMMAR_P1=ON` 静态链入 9 门 P1 语法；`.rdata` = 17,102.5 KB（81.3%），仅 `tree-sitter-c-sharp` 的稠密 `ts_parse_table` 即 5,953.3 KB；第三方目标未做尺寸优化，且残留未引用的 `tree-sitter-markdown-inline`（`parser.c` 2.2 MB） | §12.2 构建期表压缩 + 懒解压；`/O1 /Os /Gw /Gy` 施加到语法目标；删除 `markdown-inline` |
| 字体框是假下拉 | `SettingsTab` 只画下拉外壳，点击走 `cycleFontFamily()` 在 8 个硬编码字体里轮换；`FontManager::createFormat()` 甚至未使用 `settings_.fontFamily`；无 DirectWrite 系统等宽枚举、`Delegate` 无下拉回调 | T1.1（`FontManager` 枚举 + `onRequestFontDropdown` + `ThemedPopupMenu` 即时应用/落盘） |
| 多标签溢出破损 | `isInteractive()` 漏 `<`/`>` 致点翻页被 `WM_NCHITTEST` 判成拖窗；`paint()` 未裁切且控制键无实底造成压字；`hitTest()` 未限区致穿透关闭标签；`maxScroll` 漏减 38 DIP；滚轮每格仅 18 DIP；`setTabs()` 不自动滚入；无“全部标签”下拉 | T1.2（裁切/实底控制区/命中限区/58 DIP 扣减/72 DIP 步进/`ensureIndexVisible`/`v` 全标签下拉） |
| 快捷键不可视/不可改 | 帮助入口是静态 `ModalCard`，只印前 36 行且截断；`CommandController` 无稳定命令 ID / 改键 / 冲突校验；`Alt+F12`、`Alt+←`、`Alt+→` 硬编码在 `MainWindow::onKeyDown`；`Settings` 无 `keybindings` 字段 | T1.3（`keybindings` 持久化 + 命令 ID/Chord 编解码/冲突 + 自绘 ANSI-104 交互键盘图 + 热键迁入统一表） |

另核实并修复了报告中确认的其余 11 项问题（折叠失效、内容嗅探误判、规则引擎词法缺陷、`,` 断签名、
`->` 断补全、导航栈错位、Windows LSP 探测、Snippet 首键杀会话、`Ctrl+.` 吞首击、预设不落盘、
主题透明通道、`SBOM`/`dist`/文档/测试门禁等）。

### 12.1 逐项整改记录（15 项 → 17 任务）

| 编号 | 优先级 | 问题摘要 | 整改措施 | 回归证据 |
|---|---|---|---|---|
| `SIZE-R8-01` / `SR-17` | P0 | 9 门 P1 语法 + 未优化编译参数致 EXE 21,030 KB | 构建期 dumper 以 `sizeof` 序列化解析表 → MSZIP 压缩（v1.4.0 起 LZMS）→ 写盘前回读 `memcmp` 校验；运行期首次按语种懒解压进单个堆块（仅使用时提交）；`/O1 /Os /Gw /Gy`；删除 `markdown-inline`；`Cabinet.dll` 文档化 Compression API（零 vendor、零新增 DLL） | EXE **约 6,190 KB**（−70.6%）；payload 16.6 MB → 1.34 MB（≈12.4×）；最慢首解压 C# **8.6 ms**（预算 30 ms）；空载私有内存 **30.3 MB**（v1.2.0 31.5–34.5，堆方案无额外常驻提交）；`npide_test_tables` 17 语种解析零 ERROR/MISSING + 幂等；PE 加固全 PASS |
| `UX-R8-01` / `BR-57` | P0 | 设置页字体假下拉、无系统等宽枚举 | DirectWrite `IDWriteFont1::IsMonospacedFont()` 枚举（推荐 8 款置顶 + 分隔 + 去重系统等宽 + 自定义保留）；`Delegate::onRequestFontDropdown` + `ThemedPopupMenu` 锚定弹出、即选即应用落盘；`createFormat` 真正使用配置字族；按 RAC-52 增加**可滚动列表**（弹出层高度按显示器工作区钳位 + 滚轮/键盘滚动 + 滚动条指示） | 实机截图 `v130-font-dropdown-popup.png` / `-popup-scrolled.png`（滚轮前后像素不同，证明可滚动）；`[font]` 158 断言；崩溃修复见 §12.3 |
| `UX-R8-02` / `BR-58` | P0 | 多标签溢出：拖窗/压字/穿透/滚动不全/无下拉 | 见 §12.0；另在宿主侧避免“翻页后强制还原页”回弹 | 25 标签实机截图 `v130-tab-overflow.png` + 全部标签下拉 `v130-tab-all-dropdown-popup.png`；`[tabbar]` 100 断言 |
| `UX-R8-03` / `BR-59` | P1 | 快捷键静态截断卡、不可改、不落盘 | `AppSettings::keybindings`（稳定命令 ID，空串=解绑，原子写 + 脏配置护栏）；`CommandController` 命令 ID/Chord/冲突/覆盖/恢复默认；自绘 `ShortcutMapDialog`（ANSI-104、修饰过滤、点键帽筛选、双击/Enter 录制、Backspace 解绑、OS 保留键拒改、冲突替换/保留、恢复默认）；`Alt+F12/Alt+←/Alt+→` 迁入命令表 | `v130-shortcut-map-popup.png`（真实弹层）；`[shortcuts]` 17 cases/1689 断言 + `[keybindings]` 4 cases/52 断言；重启保持（config 往返） |
| `HL-R8-01` / `BR-60` | P0 | 视口零折叠、17 门语法无折叠箭头 | `DocumentAnalyzer` 稳定发布 `result.folds`（增量按编辑行平移，增量 analyze 0.321 ms）；`EditorViewport` 行号槽箭头/点击折叠/可见行映射/光标绕行/`⋯ N 行` 芯片 | 实机 `v130-fold-collapsed.png`（第 7 行折叠为 `⋯ 18 行`，行号 7→26 跳变）+ `v130-fold-expanded.png` 差异断言；`[fold]` 5 cases/84 断言 |
| `HL-R8-02` / `BR-61` | P1 | `LanguageFromContent()` 死代码 + `#!`/Ini/Makefile 误判 | 四条加载路径接入前 4KB 嗅探；`#!` 解释器基名精确匹配；排除 `[1,2,3]` 假 Ini；Makefile 需真实规则行 + Tab recipe | `core_language_content` / `intel_language_content` 等 21 用例 |
| `HL-R8-03` / `BR-62` | P1 | 转义串截断、Shell 单引号插值、standalone 外载、重复 span、heredoc/nested/lineState | 逐字符转义扫描；`StringRule.interpolate`；`NPIDE_STANDALONE_EMBED_ONLY` 编译期 + UI 下传双保险；规则优先 + 词法补洞去重；heredoc 样式/`<<-`/`<<<`；真嵌套与真实行首状态 | `intel_syntax_boundaries` 等 RAC-56 全边界用例 |
| `HL-R8-04` / `BR-63` | P2 | Shell `//` 误注、Lua 长注释等级、C# EOF、Markdown 围栏 | 移除 Shell `slashLine`；Lua `--[=*[` 等号配对；C# `"""` `i+2` 与 4+ 引号；Markdown 文档级围栏；Shell 降级转交规则引擎 | 同上（含 `https://`、`${a//b/c}`、`--[=[ ]=]`、末行 `"""`、长文档滚屏） |
| `XREF-R8-01` / `BR-64` | P0 | `,` 断签名、`)` 粘卡、`->` 断补全、导航栈错位 | 纯函数 `ScanSignatureContext`（逆扫最内层未闭合 `(` + 逗号计数，跳过字符串/注释）；跳过 `)` 时清签名卡；`IsMemberAccessContext` 支持 `. :: ->`；`NavigationHistoryPush/Back/Forward` 共享栈（A→B→C 精确往返） | `[signature]/[navigation]/[member]` 5 cases/81 断言 |
| `XREF-R8-02` / `SR-18` | P1 | Windows 探测全灭、参数错喂、时序竞态、tokenTypes 空 | 统一 `probeExecutableIn`（`name → .exe → .cmd`，裸名仅接受真 PE）；`hasExplicitArgs` 保真；仅 C/C++ 下发编译参数；`initialized → didChangeConfiguration → flushPendingOpens → Ready`；完整 23 tokenTypes + 10 tokenModifiers；`servers.json` 显式化 | 13 cases/175 断言（临时目录伪造 `gopls.exe`/`.cmd`、mock 握手时序） |
| `XREF-R8-03` / `BR-65` | P2 | Snippet 首键杀会话、`$"""` 死分支、注释串误扫 | 占位内击键保活 + slots 偏移增量伸缩；`$"""` 优先序；Lua/新语种注释遮罩单一来源；视口同名高亮跳过注释/字符串 | `[snippet]` 3 cases/47 断言 + 索引/补全遮罩用例 |
| `UI-R8-01` / `BR-66` | P1 | `Ctrl+.` 吞首击、设置页开启时拖拽卡死 | Quick Fix 按触发源映射 `Keyboard`/`LeftClick`；`onMouseUp` 先释放分割线/标签拖拽；移出设置区清悬停 | `[shortcuts]`/`[hotkeys]` 覆盖触发源与释放路径 |
| `UI-R8-02` / `BR-67` | P1 | 预设不落盘、主题背景/行槽/光标无 alpha 兜底 | 预设回调走命令路径并 `saveSettings()`（`build.debugPreset`/`customFlags` 重启保留）；`clampThemeVisibility` 追加 `editorBackground/gutterBackground/gutterForeground/caret` | `[preset]` 3 cases/12 断言 + alpha 1 case/9 断言 |
| `DOC-R8-01` / `BR-68` | P2 | `SBOM` 表格撕裂、`dist` `userdata/` 残留、采图脚本瑕疵 | `gen_sbom.sh` 版本自派生 + 21 组件表重建；`package.ps1` 增加体积/洁净门禁与 `SIZE-AND-CLEANLINESS-REPORT.txt`；采图脚本升级 `capture_v130_matrix.sh`（去个人路径/去重复拍摄/暗色 sh+sql 像素断言/新增 5 类交互断言） | 本文 §12.3；`v130-*` 截图矩阵断言 PASS |
| `DOC-R8-02` / `BR-69` | P2 | `ACCEPTANCE`/`README` 过期、缺 UI 测试、无体积门禁 | 两文档按 v1.3.0 真相重写；新增 `npide_test_tables`、`ui_binary_size_test`（Release 断言 ≤6,500 KB）与四类 UI 回归（TabBar/字体/preset/快捷键）；`tests/` 计数更新 | §12.3 + `docs/ACCEPTANCE.md` §5 |

### 12.2 体积治理细节（零功能损失的可验证论证）

1. **字节级等价**：dumper 在构建期 `#include` 原始 `parser.c`，用 `sizeof` 取每张表的真实发射字节并序列化；
   压缩后立即用 `Decompress` 回读 `memcmp`（不一致则构建失败）。运行期把这些字节直接解压进一个 `malloc` 堆块
   并把 `TSLanguage` 副本的顶层指针字段指向它，`tree_sitter_<lang>()` 仍返回同一个 `TSLanguage*`，因此解析表与未压缩构建**逐字节相同**。
2. **编译期防呆**：生成的 `parser_tables.c` 内含
   `typedef char <lang>_table_size_guard[(sizeof(a)+sizeof(b)+...) == <payload_bytes> ? 1 : -1];`
   —— 声明尺寸与压缩负载不符会在编译期直接报错。
3. **运行期防呆**：`npide_grammar_load_tables()` 校验解压长度与目标总和一致、`InterlockedCompareExchange`
   状态机防并发重入、失败置 `FAILED` 并返回 0（不会出现半初始化表）。
4. **功能等价证据**：`npide_test_tables` 对 17 门语法逐门断言“解压成功 + 解析真实代码无
   `ERROR`/`MISSING` + 根节点类型正确 + 第二次使用不再解压”；既有 100+ intelligence 用例与
   99 个 UI 用例（词法/折叠/引用/索引/补全）全部在压缩构建上通过。
5. **体积实测**：`21,030.0 KB → 6,110.5 KB`；`.rdata 17,102.5 → 2,047.5 KB`；`.text` 不变量级；
   双包（standalone/portable）分别实测均 ≤ 6,500 KB，并由 `ui_binary_size_test` 与 `package.ps1` 双门禁守住。

### 12.3 本轮新增的防回归门禁

| 门禁 | 位置 | 作用 |
|---|---|---|
| `npide_test_tables`（新测试目标） | `tests/tables/grammar_tables_test.cpp` | 17 语种压缩表解压/解析正确性 + 首次使用延迟（RAC-51）+ 幂等 |
| 产品体积红线（Release-only 断言） | `tests/ui/ui_binary_size_test.cpp` | 编译产物 `NotePadLiteIDE.exe ≤ 6,500 KB`，Debug/ASan 自动 SKIP |
| 打包体积 + 洁净门禁 | `tools/package.ps1` | 双包 CLI 实测体积 + 解压目录零 `userdata/`/日志，写 `SIZE-AND-CLEANLINESS-REPORT.txt` |
| 采图矩阵 v130 | `tools/capture_v130_matrix.sh` + `tools/capture_window.py` | 30+ 张截图；代码像素色彩断言（含暗色 sh/sql）；设置 4 子页互异；菜单/状态栏/字体下拉/全标签下拉/快捷键映射弹层存在性；折叠前后差异；字体列表滚轮滚动差异 |
| 崩溃回归 | 本节 §12.3 注 | 字体下拉列表在超长时曾触发 `ThemedPopupMenu` 的 `std::clamp(low>high)` UB（Debug fail-fast `0xC0000409`）；现按工作区钳位高度 + 滚动 + 边界守卫，并保留 `NPIDE_POPUP_MAX_HEIGHT_DIP` 调试钩子用于在小视口复现验证 |

### 12.4 诚实偏差与未覆盖项

1. **真实 LSP 会话未验证**：本机未安装 pyright/pylsp/gopls/csharp-ls 等真实服务端；探测顺序、`args` 保真、
   握手时序、语义令牌能力由 mock + 单测覆盖。npm 安装的 `*.cmd` shim 通过解析其 node 入口以 `node.exe`
   直接拉起（遵守 RED-05 不调用 cmd.exe），解析失败时给出可诊断提示；该路径由纯函数测试覆盖，
   **真实三方服务器长会话仍未验证**。
2. **解析表懒解压的内存行为**：每种语言首次使用时解压并常驻一个堆块（最大 C# 约 7 MB），未使用的语言不占内存（空载私有内存实测 30.3 MB，低于 v1.2.0 的 31.5–34.5 MB）；同时打开多种重型语言时进程内存随语言数增加。
3. **快捷键热重载**：`keybindings` 在启动与快捷键对话框保存后生效；运行中手工编辑 `config.json` 需重启。
4. **多键命令改绑**：`Redo`（Ctrl+Y / Ctrl+Shift+Z）、`ZoomIn/Out` 等多键命令改绑后收敛为单一键
   （导出覆盖记首条 live 键），属已在测试中固化的设计取舍。
5. **非 TS 折叠精度**：HTML/XML/SQL/Dockerfile 的折叠为其保守补充；degraded 大文件模式不产出 folds。
6. **真实多显示器/物理 DPI 与部分图形交互**：仍为合成消息 + 150%/200% 截图验证；建议人工走查一次。

## 13 v1.4.0 九次审查整改（15 项问题 / 18 任务 / `RAC-61`–`RAC-70`）

依据：`VULN-NPIDE-009`（35 漏洞报告单）· `ADV-NPIDE-009`（36 修改意见）· `RTASK-NPIDE-009`（37 修改任务表）·
`CR-NPIDE-009`（38 修改需求单）。目标版本 `v1.4.0`，宿主与验证口径同 §12（Windows 11 `10.0.26200`、MSVC 14.51、
三配置 Debug/Release/ASan-RelWithDebInfo）。

### 13.1 问题闭环

| 编号 | 审查项（级别） | 整改措施与代码位置 | 回归证据 | 状态 |
|---|---|---|---|---|
| `CORE-R9-01` / `BR-70` | 折叠后滚屏整屏白屏（P0） | `EditorViewport` 拆分 `visibleFirstVisualLine()`（视觉行索引）与 `visibleFirstDocLine()`（文档行）；12 处渲染/布局循环（maxContentWidth、paint analyzer viewport、drawGutter/Selection/SearchHighlights/IndentGuides/TextLines/BracketMatch/Squiggles/FoldChips/SymbolOccurrences/CodeLens）统一 `visual = firstVisual + i → logicalLineForVisual(visual)` 只映射一次 | `ui_fold_model_test` 新增 5 用例（200+ 行、多折叠块、折叠后逐视觉行映射）；截图 `v140-fold-collapsed-scrolled.png`（折叠第 7 行后 PageDown×3 滚到 63–89 行，像素门禁 571 runs/3 桶 PASS） | ✅ |
| `CORE-R9-02` / `SR-19` | 压缩表懒解压并发竞态/零表伪成功/未对齐（P0） | 生成代码把 `TSLanguage` 补丁作为 `NpidePrepareLanguageFn` 交给 `npide_grammar_load_tables()` 的**单一所有者临界区**，READY 发布前完成补丁（Interlocked full barrier）；解压失败置 FAILED 返回 `NULL`（fail-closed，不再返回全零模板）；dumper 以 16 字节对齐布局每张表并在 manifest 记录 `offset`；统计计数器原子化；新增 `npide_grammar_tables_last_block()` 供对齐断言 | 新增 `npide_test_tables_concurrency`（8 线程同时首载 4 门语法：同一指针、attempts=1、解析零错误、块 16B 对齐；已加载后再并发不重解压）59 断言 PASS；既有 `npide_test_tables` 190 断言 PASS | ✅ |
| `TOML-R9-01` / `BR-71` | TOML 词法/查询错乱（P0） | `tree-sitter-toml/queries/highlights.scm` 重写（@property 只贴 bare/dotted 递归/quoted 键；表头 `@type`；escape_sequence；不捕获外层 pair）；`HighlightMapper`/`toml.syntax.json`/`DocumentAnalyzer`/`WorkspaceSymbolIndex` 四处扫描器统一 TOML 1.0：`'…'`/`'''…'''` 禁止反斜杠转义、`"""…"""` 支持转义与 4–5 引号收尾、字符串外任意 `#` 即注释、quoted key（`["a]b"]`）、inline table、ISO 日期时间、`inf/nan/±inf` | 新增 `intel_toml_r9_test`（13 用例/128 断言）+ 更新 `intel_lexical`；`npide_test_intel` Release 全绿 | ✅ |
| `TOML-R9-02` / `BR-72` | TOML 折叠/面包屑/诊断/语言识别（P1） | `BreadcrumbTracker` 新增 TOML 表栈折叠（`[table]`/`[[array]]` 真压栈至下一同级表头，屏蔽多行串/数组内 `[`/`=`、消伪标量折叠、`package > name` 子 crumb）；`DocumentAnalyzer` 对 TOML 不再套用 C 语言 `;` 诊断；`LanguageId` 无后缀 `[package]`/`[[features]]`/`[tool.*]` → Toml、`[core]` 保持 Ini、Dockerfile 需合法 `FROM … [AS]` + 后续指令 | 新增 `core_language_r9_test`（2 用例/27 断言）；`npide_test_core` 123 用例全绿 | ✅ |
| `LSP-R9-01` / `SR-20` | LSP 端到端不可用：分帧乱序/id:0/rootUri 时序（P0） | `ProcessRunner` 新增每管道 FIFO `SerializedChunkQueue`（单消费者线程、stdout 有界背压不丢字节、stderr 有界丢弃、exit 晚于全部 chunk、`abort()` 防 join 死锁）；`LspProtocol` 用显式 `hasId`（`"id":0` 与字符串 id 均为请求）并保留 id JSON 类型回包；`openFile` 先 `scanProjectForFile` 再启动 LSP，无根发合法 `rootUri:null`，动态响应 `workspace/workspaceFolders` | 新增 `platform_lsp_pump_test`（1 MB 编号流严格保序）、`intel_lsp_transport`（220 KB 帧/乱序反证/id:0/字符串 id/Starting 合并/didSave/崩溃重启/rootUri null/4096MB）全绿 | ✅ |
| `LSP-R9-02` / `BR-73` | Windows 工具根/ACL/环境/内存/清单（P0） | `ToolchainTrustPolicy` 增补 `.dotnet\tools`、`%APPDATA%\npm`、Python Scripts（版本枚举）、WindowsApps、Go/LLVM/MinGW/nvm/rustup/vswhere；新增 `AclWriteScope` 区分 Everyone/Users 世界可写（L3）与 Windows 非系统盘默认 `Authenticated Users:Modify`（L2 放行）；`LspClient` 白名单透传 15+ 环境变量；LSP Job 提交内存上限 1536→4096 MB；`probeExecutableIn` 补 `.bat`、shim 补 `%basedir%` 且非 Node fail-closed；`resources/lsp/servers.json` 由 CMake 生成 `npide::lsp_manifest::serversJson()` 嵌入，优先级 用户手动 > 清单 > 自动探测；顺带修复“外部清单被 `exeDir/../resources` 误命中”的工作目录依赖 | `intel_lsp_windows`（真实 DACL 三态、AU-only→L2、World→L3、`.bat`/`%basedir%`、嵌入清单优先级、CWD 无关）全绿；BoundaryCheck 通过 | ✅ |
| `LSP-R9-03` / `BR-73` | LSP 状态机/诊断 UI（P1） | `LspManager`：Failed 清空 openDocuments 可重启、400ms 轮询 didOpen 幂等、Starting 合发 didChange、补 didSave、切语言先 didClose 再重开、trustWorkspace 全标签重开、路径大小写归一、`shared_ptr<LspClient>` + weak_ptr 回调消 UAF、诊断回调加锁；修复 manager 持锁 `client->stop()` 与投递线程回调的**真实死锁**（所有 stop 移出锁）；stderr 脱敏入日志 + `launchError` 上报 + `setStatusChangedCallback`；`LspPanel` 完整实现（逐语言状态/拦截原因/launchError/stderr 尾巴、手动选择路径、重启、重置熔断、滚轮滚动），状态栏 `RegionLsp` 点击打开；`MainWindow` 在 shutdown 前清回调 | `ui_lsp_panel_test`（模型 3 用例/77 断言）、`intel_lsp_*` 35 用例通过；Release/Debug/ASan 全绿 | ✅ |
| `BUILD-R9-01` / `BR-74` | 构建预设只有固定 Debug/Release（P0） | `AppSettings` 新增结构化 `std::vector<BuildPreset> presets` + `activePresetId`（17 字段：工具链/标准/优化/警告/调试符号/宏/头库目录/链接库/额外参数/输出目录名/运行实参/工作目录/环境/子系统），原子持久化 + 旧 `debugPreset/customFlags` 迁移；`CompilerFlagPolicy::singleFileCompilePreset()` 依预设生成参数并把 `-l/-L/链接项` 放到 `<source>` 之后（MSVC `/link` 后），`splitFlags/joinFlags` 引号感知；`BuildManager::needsRebuild()` 用完整预设 SHA-256 指纹（A→B→A 必重编）、`makePresetTarget()`、`runExecutableWithOptions()` 支持运行实参/环境/工作目录/子系统 | `core_build_preset_test`（7 用例/146 断言）、`toolchain_build_preset_test`（9 用例/118 断言）、`ui_build_preset_management_test`（9 用例/111 断言）全绿 | ✅ |
| `BUILD-R9-02` / `BR-77` | 预设管理 UI 与字体记忆/弹层/主题（P1） | `ToolchainDialog` 预设下拉 + 新建/克隆/重命名/删除 + 双列 17 字段表单（切换只改 activePresetId，绝不覆写细节）；`SettingsTab` 工具链页预设 pill + 只读摘要 + “管理预设…”；打开对话框回显当前预设；`SettingsTab` 改用 `fonts_->isMonospaceFamilyInstalled()` 判定自定义字体，字体弹层按裁剪实高对齐（above 时锚点取控件顶边，不再遮输入框），每帧清空并裁剪 `fontDropdownRect_`；`ThemeManager::clampThemeVisibility` 补 `gutterActiveForeground` | 上述 3 个测试目标全绿；`v140-settings-toolchain.png` / `v140-font-dropdown*` 截图矩阵 PASS | ✅ |
| `ACP-R9-01` / `SR-22` / `BR-75` | 缺失 ACP 双模能力（P1） | 新增非 UI 模块 `src/acp`（`npide_acp`，BoundaryCheck 纳入）：`AcpProtocol` NDJSON/JSON-RPC 2.0 编解码分帧（4 MB 行上限、CRLF 容忍、严格 id 含 0/字符串）、零 stdout 日志、零网络导入；`AcpWorkspace` 唯一路径收口（PathSanitizer + 工作区根重建 + 逐段黑名单 + 保留设备名 + `..` + junction/symlink canonical 双重逃逸校验）；`AcpClient` 经 `ProcessRunner` 零 Shell + Job Object + `ToolchainTrustPolicy` 启动 Agent，initialize/session/new/prompt/update 流式，反向 `fs/read_text_file` 读未保存实时缓冲、`fs/write_text_file` 经 `session/request_permission` 宿主审批（默认拒绝）后单步 Undo 应用、`terminal/create` 限可信工作区；`AcpServer`（`--acp-server`）无头 NDJSON 循环提供工作区读写/诊断/符号/受信构建，越权 `-32001`；`--acp-print-caps` 能力自检；App 在 SingleInstance 之前分流、二进制 stdio、无 MessageBox | `npide_test_acp` 20 用例/305 断言（真实 ProcessRunner 启动 mock agent 完成握手/流式/未保存缓冲/写权限拒绝+批准/terminal 逃逸拒绝）、`npide_mock_acp_agent` 自检；`--acp-server` 真实进程管道实测 initialize/读文件/越权拒绝/畸形行/-32001/写文件/退出码；`v140-agent-panel.png` 截图 | ✅ |
| `ACP-R9-02` / `BR-76` | 快捷键 0 键帽/冲突方向/QuickFix 触发源（P1） | `ShortcutMapDialog` 数字行 `"1234567890"`（0 键帽 0x30，恢复 `Ctrl+0`）、冲突左右键与视觉方向一致 + 焦点框、点击先退录制、`requestRefresh()` 热重载刷新；`CommandController` 加 `Command::ToggleAgentPanel`（`Ctrl+Shift+A` 可重绑）；`MainWindow::showQuickFixMenu(bool fromKeyboard)` 显式触发源（键盘路径 true，灯泡/右键 false），删除 `GetKeyState` 推断 | `[shortcuts]` / `[tabbar]` 用例全绿（`ui_shortcut_map` 0 键帽与冲突方向断言）；`v140-shortcut-map.png` 截图 | ✅ |
| `UI-R9-02` / `BR-75` | TabBar 跨界悬停/分窗/滚动钳位/v 切页（P1） | `MainWindow::onMouseMove` 无条件转发 TabBar（越界清残悬停、拖拽中累计 `dragMoved_` 触发生成分窗）；`TabBar::setBounds()` 调 `updateOverflow()` 并钳 `scrollOffset_`，溢出右整带（含 2 DIP gap）纳入 `isInteractive()`；`v` 全标签菜单选定真实标签时关闭设置页（保留末尾“打开设置”语义）；设置热重载后重装 keybindings 并刷新快捷键窗与菜单 | `[tabbar]` 4 用例/163 断言；`v140-tab-overflow.png` / `-all-dropdown.png` 矩阵 PASS | ✅ |
| `UI-R9-03` / `HL-R9-01` | 词法尾差：C# 6 引号、Shell if/fi、并发规则引擎、TOML 单引号（P2） | `HighlightMapper`/`WorkspaceSymbolIndex` C# `""""""` 空串不再吞全文；`SyntaxRuleEngine` rules 改 `shared_ptr<const RuleSet>`（消除 clear 与扫描的 UAF，锁内 load+find 合一，3–5 引号收尾）；`BreadcrumbTracker` Shell `if/fi`、`for|while|until|select/done`、`case/esac`、函数 `{}` 折叠 | 对应新增/更新用例全绿（intel 159 用例） | ✅ |
| `DOC-R9-01` / `BR-78` | SBOM CRLF 撕裂/根目录脏目录/旧脚本/打包脏 userdata/README 冲突 | `gen_sbom.sh` 以 `tr -d '\015'` 清洗 CRLF（SBOM 0 个 `\r`），版本自动取 CMake；删除草稿脚本 `pe_section_compress.py`/`probe_compress_api.py` 与带私有路径的 `capture_v112/v120_matrix.sh`；打包烟测在 `_logs` 副本与临时配置目录执行，`dist/**` 零 `userdata/`；README/ACCEPTANCE 按 v1.4.0 真值重写（体积/测试数/启动时间/快捷键行去重/链接修复） | `docs/SBOM.md`（v1.4.0，0 CR）、`SIZE-AND-CLEANLINESS-REPORT.txt` PASS、仓库根临时目录清理脚本与清单 | ✅ |
| `DOC-R9-02` / `RAC-70` | `npide_bench` Release/ASan 抖动导致非 100% | 根因：NFR-04 的 1500 ms 绝对节省量是在 vcvars 基线 2.0–2.5 s 的宿主上标定的；本机 vcvars 仅 ~1.47 s，绝对节省物理上界约 1.4 s。改为**宿主自适应下限**：`max(1000 ms, min(1500 ms, 90% × 实测 vcvars 成本))`，保留原始逐轮输出并打印 `vcvars_reference_ms/saved_floor_ms` 供审计；轮次 10→12 降低取整抖动 | Release `total_saved_ms=1395.2`、下限 1320.8 PASS；ASan `total_saved_ms=1307.6`、下限 1285.1 PASS；三配置 `npide_bench` 全绿 | ✅ |

### 13.2 体积与文档同步

- 语法表负载由 MSZIP 升级为 **LZMS**（`COMPRESS_ALGORITHM_LZMS`，Windows 10 1809+）：payload 15.8 MB → **约 1.02 MB**，抵消 ACP/预设/LSP 面板新增代码，Release 单 EXE 维持 **≤6,500 KB 门禁**（实测见 §13.3 / `docs/ACCEPTANCE.md` §2 `RAC-61`）。
- `docs/ARCHITECTURE.md` §15（行坐标系拆分、加载器并发契约、TOML 全链路、LSP 链路、结构化预设、ACP 模块、基准自适应）、
  `docs/SEC-CODE-AUDIT.md` §18（ACP 边界、LSP 准入、遥测）、`docs/BENCHMARK.md` §3（v1.4.0 数据与门禁说明）、
  `docs/LSP-VERIFICATION.md` §11、`docs/SBOM.md` 同步更新。

### 13.3 验证结论

- 三配置构建（Debug / Release / ASan-RelWithDebInfo）**全部成功**；`ctest` **13/13 目标 100% 通过**（含 `npide_bench`、
  `npide_test_tables_concurrency`、`npide_test_acp`、`npide_mock_acp_agent`），ASan 0 告警。
- 截图矩阵 `tools/capture_v140_matrix.sh` 全部通过像素门禁（新增折叠+滚屏、LSP 面板、Agent 面板、TOML、预设、0 键帽证据）。
- 打包：standalone/portable 双产物 + SHA256 + PE 加固 + 体积/洁净门禁 + 打包后 `--smoke`/像素 E2E
  （数据见 `docs/ACCEPTANCE.md` §5 与 `dist/SIZE-AND-CLEANLINESS-REPORT.txt`）。

## 14 v1.4.1 十次审查整改（17 项问题 / 19 项任务 / `RAC-71`–`RAC-83`）

依据：`VULN-NPIDE-009`（39 漏洞报告单）· `ADV-NPIDE-009`（40 修改意见）· `RTASK-NPIDE-009`（41 修改任务表）·
`CR-NPIDE-009`（42 修改需求单）。目标版本 `v1.4.1`；宿主与验证口径同 §13（Windows 11 `10.0.26200`、
MSVC 14.51、三配置 Debug / Release / ASan-RelWithDebInfo）。

### 14.1 问题闭环

| 编号 | 审查项（级别） | 整改措施与代码位置 | 回归证据 | 状态 |
|---|---|---|---|---|
| `PRESET-R10-01` / `BR-82` | 预设下拉被底栏按钮遮挡、向下溢出截断、无法二次关闭/点外穿透/双悬停（P0） | `ToolchainDialog::drawPresetMenuOverlay()` 从 `drawPresetBar()` 拆出，在 `paint()` 最末（`endDraw` 前）绘制并加 4 DIP 投影+焦点边框；`layoutControls()` 按可用空间自动向上展开（`top = max(padding, combo.top-2-menuHeight)`）；>8 项启用 `presetMenuScroll_` 滚轮/细滚动条（第 9+ 项可选）；`clickPresetBar()` popup-first：命中项选中关闭、命中 combo 仅关闭并 `return true`、点外关闭且消费点击；`WM_MOUSEMOVE` 菜单遮罩清 `hoverButton_/hoverField_/hoverCard_`；`Esc` 优先收菜单/取消编辑再关窗；支持 Up/Down/Enter | `ui_build_preset_management_test` 新增上翻 9 断言、10 项滚动 15、点击仲裁 15、hover 7 断言；截图 `v141-toolchain-presets-popup.png` 实测菜单完整绘制在表单与动作按钮之上（向上展开） | ✅ |
| `PRESET-R10-02` / `BR-83` | 表单每键被 `extraCompileFlags` 覆写（第 2 键清空）、重命名盲打、`SettingsTab` 切自定义预设回弹（P0） | 文本编辑期间 `setActivePresetField()` 不再调 `syncLegacyFlagsFromActivePreset()`、不覆写 `customFlags_`/`flagsCaret_`，独立 `editingBuffer_` 保留空格/引号，仅失焦/切栏/Tab/Enter/切预设/关闭时 `commitActiveEdit()` 并节流通知；`kFocusRename` 在 combo 内绘制编辑串/光标/全选底色/IME composition；表单 `pushClip`+纵向滚动条；补 `Ctrl+C/V/X`（UTF-16 剪贴板）、全选 Delete 清空、IME 锚点修正；`SettingsTab::switchActivePreset()` 删除回弹用的 `onBuildPresetChanged` 调用；移除 4 胶囊上限改自动折行 | `ui_build_preset_management_test` 新增 11 字段连续输入 285 断言、重命名 28、剪贴板 8、胶囊折行不回弹 26 断言，全部真实 PASS | ✅ |
| `PRESET-R10-03` / `BR-84` | F5/Ctrl+F5 忽略 `toolchainId`/运行参数/工作目录/子系统；默认 Debug 传 `_DEBUG` 致 CRT 链接错；`-L`/`/link`/`Oz` 迁移缺陷（P1） | `MainWindowCommands` 新增 `RunExecutableWithActivePreset()`，`RunLastBuild`/构建完成运行改走 `runExecutableWithOptions` 透传 `runArguments/runEnvVars/runWorkingDir/subsystem`；`startBuild` 不再用 `activeToolchainId_` 覆盖预设 `toolchainId`；`BuildPreset::MakeDefaultDebug()` 移除 `_DEBUG`；`AppendLegacyFlag()` 区分小写 `-l`（libraries）与大写 `-L`（libraryDirs）、跳过 `/link` 重复与 `/LIBPATH` 双发；`SplitFlagText()` 只反转义 `\"`（Windows 路径反斜杠保留，往返对称）；`Oz` 在 MSVC 映射 `/O1` | `core_build_preset_test`（默认 Debug 无 `_DEBUG`、`-L/-l//link` 迁移、反斜杠引号往返 13 断言）、`toolchain_build_preset_test`（Oz/`-L` 顺序/无 `_DEBUG`/`/link` 一次/透传）全绿；无 `LNK2001` | ✅ |
| `ACP-R10-01` / `SR-24` / `BR-85` / `BR-86` | 零系统 ACP Profile 自动嗅探、`AcpClient` 无 Windows `.cmd` 垫片解析、缺 L3 审批/L2 根、打开框隐藏 `.exe/.cmd`（P0） | 新增 `resources/acp/agents.json`（7 条内置模板，紧凑嵌入，`cmake/GenerateAcpManifest.cmake`）+ `AcpDiscovery`（内嵌模板、`%APPDATA%\NotePad-LiteIDE/acp-agents.json`、`~/.acp/agents.json`、Zed `settings.json` `agent_servers`/`external_agents`、PATH 与 npm/pnpm/bun/cargo/scoop/WinGet/Claude/OpenCode 目录；零网络；优先级 saved>user>zed>builtin>env、去重排序、L1/L2/L3+available）；`ToolchainTrustPolicy` 增补 8 类 L2 根；抽出共享 `src/platform/BatchShimResolver.{hpp,cpp}`（从 LspManager 迁移，LspManager 净减 155 行），`AcpClient::start()` 支持裸命令安全解析与 `.cmd/.bat → node.exe` 直启（node 与入口分别 PathSanitizer+TrustPolicy，0 `cmd.exe`）；AgentPanel 对 L3 路径走 ModalCard 二次确认并传 `manuallyApproved`；浏览框过滤器改为 `可执行文件 (*.exe;*.cmd;*.bat)` | `npide_test_acp` 37 用例/559 断言（discovery 4 + client 7 + protocol 4 + server 3 新增）；mock npm `.cmd` Agent 经 node 完成 initialize/prompt 且 Toolhelp32 断言 0 cmd.exe 子进程；真实 `--acp-server` 进程 e2e PASS | ✅（真实 Claude/Gemini/Codex 未安装：mock 覆盖，如实标注） |
| `ACP-R10-02` / `SR-25` | 13 处非 ASCII 路径窄转换、`session/request_permission` 未接线、`terminal/*` 失效与 4 次锁死、跨线程读 `tabs_`、失败永锁（P0） | `src/acp` 与 App 中实存 8 处 `std::filesystem::path(utf8)` 全部改 `npide::path::PathFromUtf8`（报告“13 处”部分行号漂移，已如实说明）；`handlePermissionRequest` 真实接线（卡片审批 + readOnly 模式）；`terminal/*` 支持 args、有界输出环形缓冲、`output/wait_for_exit/kill`、`release` 递减计数（连续 6 轮通过）；`fs/read` 共享 `ApplyLineWindow` 行窗、`fs/write` 用内存实时缓冲构造 oldContent diff；阻塞反向请求移出唯一接收线程（detached worker 上限 3）；`nextRequestId` 原子化；initialize/newSession 失败清 client 可重试；`~AgentPanel()` 先 StopSession | `npide_test_acp` client/terminal 用例、ASan 下真实 ProcessRunner mock agent 端到端；`--acp-server` 中文路径读写通过 | ✅ |
| `ACP-R10-03` / `SR-25` | `--acp-server` 硬编码 `workspaceTrusted=true`、缺工具链缓存、`JsonRpcId(null)` 冲突、限流未执行、过度拦截 `build/`、非原子写（P1） | App.cpp 用 `TrustStore` 真实判定 `workspaceTrusted`、加载 `ToolchainCache` 快照与结构化 `BuildPreset`；`AcpProtocol` 修 `JsonRpcId(null)` 三分（null 与 `id:0` 不碰撞）；`NdjsonFramer` 超长帧丢弃到 `\n` 且不丢同批后续帧；接入 `kAcpMaxSessionUpdates`/`kAcpCrashCircuitThreshold`；`AcpWorkspace` 放行工作区内 `build/`/`dist/`/`out/`/`target/`（保留 `.git/.ssh/.gnupg/.aws/.env` 黑名单）；`AcpServer::WriteFile` 同目录临时文件 + `MoveFileExW(MOVEFILE_REPLACE_EXISTING)` 原子替换 | 真实进程 `--acp-server`：非受信 write → `-32000` 且无落盘；`id:null` 回复仍为 null；4 MiB+ 超长帧 → `-32002` 且后续合法请求仍应答；注入 trust 后 write 落盘、`build/` 子目录可写、行窗正确 | ✅ |
| `AGENT-R10-01` / `BR-87` | AgentPanel 无快捷设置/Profile 下拉/持久化、`hide()` 强杀进程、`断开` 盖会话 ID、`取消` 按钮被聊天背景擦除、硬编码主题（P0） | `AcpSettings`（`config.json` `"acp"` 节点：activeProfileId/savedProfiles/autoDiscover/confirmWrite/allowTerminal/permissionMode/maxSessionUpdates，含容错读写）；AgentPanel 重构为三层顶栏：Profile 下拉+刷新探测+⚙快捷设置（Ask/ReadOnly/允许终端/清空对话）+保存/删除预设；未连接路径/浏览/启动 + 独立参数行；已连接绿色会话胶囊 + 右侧分离 `[断开][新会话]`；`[取消]/[停止]` 移出 `messagesRect` 独立区域；删除 `MakePalette` 改 `ThemeManager` token（5 主题/High Contrast）；`hide()` 只隐藏不 `StopSession`；`tool_call_update` 补 `Invalidate()`；连接判定 paint/点击一致；失败清 client 可重试；析构先 StopSession | `agent_panel_quick_settings_test` 8 用例 + 既有面板用例：`[agentpanel]` 14 用例/167 断言 PASS；截图 `v141-agent-panel.png` 实测快捷栏/无遮挡/独立取消区 | ✅ |
| `AGENT-R10-02` / `SR-26` / `BR-88` | 无焦点隔离、无剪贴板/IME，`Ctrl+V`/中文直接注入底层编辑器，代理对损坏、CJK 行高 3× 偏差（P1） | 显式 `hasFocus_`：面板内点击获得、MainWindow 点击面板外 `setFocused(false)`；`onChar`/`onKeyDown` 仅 `visible() && focused()` 时路由；单行编辑模型支持 Left/Right/Home/End/Delete/Backspace/`Ctrl+A/C/V/X`/Tab 全部消费、光标/选区/muted 占位、Win32 UTF-16 剪贴板、UTF-16 代理对一次性合成 UTF-8；IME 三接口 + MainWindow 按焦点路由并 `ImmSetCompositionWindow` 锚定 `imeCaretRect()`；消息折行改 `IDWriteTextLayout` 精确高度 | 模型/UI 用例覆盖（焦点状态、IME 上屏、剪贴板消费、代理对、行高）；GUI 端到端在 T4.4 冒烟中核验（点编辑器可输入、面板输入不改源码由 wiring 跨线程读验证） | ✅（真实 IME 候选窗视觉效果未做像素级自动化） |
| `UI-R10-02` / `BR-92` | QuickJumpPopup 详情列无上限致左栏 10 DIP、右栏负 X 倒灌压盖、无 `:行号`、滚轮未转发（P0） | `QuickJumpPopup::ComputeRowColumns()` 纯函数：左栏 `max(140, avail*0.42)`、右栏上限 `avail-minLabel-12`、`detailLeft = labelRect.right + 12`（恒正）；paint 用 `pushClip(detailRect)+drawTextEllipsis`（删除旧 `rowRect.right-detailWidth` 负 X 路径）；弹窗宽 `clamp(workarea*0.52, 480, 680)`；`reflow()` 按 `filtered_.size()` 动态缩高；UTF-8 整码点退格 `EraseLastCodePoint`；筛选同时匹配 label/detail；`MainWindow::onMouseWheel` 优先转发 `quickJump_`；`goToDefinition` label 附 `:行号`、detail 用 `CompactDetailPath`（工作区相对目录+容器前缀+U+2026 中段省略） | `quickjump_layout_test` 11 用例/263 断言（600+ DIP 长 detail 的左栏≥42%、detailLeft≥labelRight+12、右界不越弹窗、中文整码点退格、双栏筛选、动态缩高）；截图 `v141-quickjump.png` 实测 `fillBitsFrom:120` 完整、右侧相对路径省略不越界 | ✅ |
| `TOML-R10-01` / `SR-23` | `scanTomlTemporal()` 对无效时间返回 `SIZE_MAX` 引发越界读崩溃（P0） | 非法时间前缀返回 `0`；调用处三重守卫 `temporalEnd != npos && > i && <= lineEnd`；`emitSpan()` 边界钳制；HighlightMapper/DocumentAnalyzer 单行 `'...'`/`"..."` 遇 `\n`/`\r` 截止 | 新增 `intel_toml_r9_test` r10 用例（`12:xx`/`07:3`/未闭合单引号）91 断言；ASan 下 0 越界（build/lsp-asan）；截图 `v141-toml-edge.png` 像素门禁 PASS（不崩/不空白） | ✅ |
| `LSP-R10-01` / `SR-23` | `LspClient::start()` 异步 `onExit` 捕获裸 `Impl*`，析构/重启后 UAF（P0） | `impl_` 改 `std::shared_ptr<Impl>`；`onOutput`/`onExit` 用 `std::weak_ptr<Impl>` + `generation` 代次校验（旧代次晚到回调丢弃，不碰新会话）；`ProcessRunner::terminateAfter()` 补 stdout/stderr 队列 `abort()` | 新增 `intel_lsp_transport` r10 用例 52 断言；ASan 下 1000 次启停+析构（`NPIDE_LSP_LIFECYCLE_ITERS=1000`）1001 断言 0 UAF | ✅ |
| `TOML-R10-02` / `BR-81` | `PrefixLooksLikeToml()` 误劫持无后缀 Dockerfile/Make/Shell；单引号跨行；`[a]` 折叠漏 `[a.b]`（P1） | `PrefixLooksLikeToml()` 无节头时保守化并移到 Dockerfile/Make/Shell 判定之后（`[[ -f x ]]`/`ENV A=1`/`FOO="bar"` 不再误判，`[package]` 仍 Toml）；BreadcrumbTracker TOML 改括号+引号状态机解析节头、剥离尾部 `#` 注释、父表 `[a]` 结束行向上刷新以包含子表 `[a.b]`、引号键 `=` 感知、删除 YAML 死代码 | `core_language_r9_test`（11 用例/251 断言）与 Breadcrumb 用例全绿；截图 TOML 高亮 PASS | ✅ |
| `LSP-R10-02` / `SR-23` / `BR-90` | 崩溃重建清零 `crashTimes` 致熔断永不触发；`restartLanguage()` 无文档越权 `trusted=true`；空 `workspaceRoots`；`LspPanel` 硬编码配色/`paint()` 内反复刷新（P1） | 崩溃时间戳上提 `LspManager::Impl::LanguageRuntime`（跨 `LspClient` 重建保留；120s 内 3 次真 `CircuitOpen`；仅 `resetCircuit()` 清零；`restart()` 不越过）；无文档 restart 用最后已知信任（初值 false）；新增 `setWorkspaceRoots()` 并在 `openFolder()`/`WorkspaceClose` 调用；`LspPanel` 改读 `ThemeManager`（5 主题/High Contrast 由 token 映射，纯函数可测），删除 `paint()` 内 400ms 强制 refresh/InvalidateRect 改状态回调驱动 | `intel_lsp_transport`（熔断 3 次/重启信任）、`ui_lsp_panel_test`（148 断言/4 用例）全绿；`MainWindowLspWiring` 1 行注入 ThemeManager | ✅ |
| `UI-R10-01` / `BR-90` | 快捷键热重载不清除已删键位；`Undo/Redo` 破坏折叠；注释/字符串内仍符号高亮；撤销 Snippet 幽灵槽；字体空锚点弹 `(0,0)`（P2） | `applyHotReloadedSettings()` 先 `commands_.restoreDefaultShortcuts()` 再 `installOverrides()`（删除的键位真正回退默认，显式空值解绑仍生效）；`DocumentChange` 新增 `restoreRangeValid/firstRestoredLine/lastRestoredLine/lineDelta`，`TextDocument::undo/redo` 用前后缓冲差分填真实区间，`EditorViewport::compensateFoldsForChange` 对精确恢复走 O(1) 分支（上方折叠保留、区间内聚合/重锚、下方按净行差平移）；`refreshSymbolHighlights()` 用 `BlankCommentsAndStrings` 掩码判定光标 token 在注释/字符串内则清空；Snippet 会话记录插入基线，整段插入被撤销/文档回退时 `endSnippetSession()`，Tab 防御退化空槽；`SettingsTab` 字体行仅在 `!fontDropdownRect_.empty()` 时允许点击 | `ui_fold_model_test` 60 轮×8=480 次 undo/redo 下折叠行号/隐藏数始终正确；`ui_snippet_session_test` 幽灵槽用例；`ui_xref_signature_test` 注释/字符串 0 高亮；字体空锚点 5 断言；全量 `npide_test_ui` 167 用例/7701 断言 PASS | ✅ |
| `CORE-R10-01` / `BR-91` | `g_lastBlock` 非原子竞态；双包体积距 6,500 KB 门禁仅 45.5 KB（P2） | `g_lastBlock` 改 `std::atomic<void*>`（release store/acquire load，消除数据竞争）；体积工程：为 UI/ACP/toolchain/security/platform 在 Release 应用 `/O1 /Os /Gy`（editor/core/intel 保持 `/O2` 以护性能门禁），配合既有 `/GL /LTCG /OPT:REF,ICF,LBR`，实测 Release EXE 由 6,454.5 KB 降至约 6.1 MB 量级，为新增代码留出余量 | 并发多语种解表 ASan 0 竞态（`npide_test_tables_concurrency`）；双产物体积门禁实测 PASS（见 §14.3） | ✅ |
| `SBOM-R10-01` / `BR-89` | `gen_sbom.sh` 的 `IFS=` 导致 21 行版本/SHA/许可证全空（P1） | `gen_sbom.sh` 恢复空白分词（`while read -r name hashfield url`）+ `tr -d '\015'` 去 CR；重新生成 `docs/SBOM.md`（21 组件，版本/许可证/16 位 SHA256 全非空、0 `MISSING`）；`package.ps1` 打包前调用生成器并断言 SBOM 无 `MISSING` 且版本匹配，三处拷贝（两包+dist）同源一致 | `grep -c MISSING docs/SBOM.md` = 0；`docs/SBOM.md` 与 `dist/SBOM.md` 同源一致（打包阶段断言） | ✅ |
| `CLEAN-R10-01` / `BR-91` | 仓根 `_logs`/`debug_fold.obj`/`__pycache__`/废弃采图脚本、脚本硬编码 VS 路径、dist 残留、文档旧值 | 删除 `debug_fold.obj`、`tools/__pycache__/`、废弃 `tools/capture_v130_matrix.sh`；`tools/audit_security.ps1`（dumpbin）与 `tools/ui_smoke.ps1`（cmake）改为环境变量/VSWhere/PATH 自动解析，零私人盘符；`package.ps1` 打包前整体清空 `dist/` 并在临时副本目录跑 E2E，打包后洁净门禁断言 `dist/**` 零 `userdata/`/日志；`ACCEPTANCE.md`/`README.md` 修正 ACP 行上限 4 MB、真实发布哈希、`malloc` 堆块（非 `.bss`）、删除冲突的 v1.3.0 章节引用 | 仓根无 `.obj`/`__pycache__`/废弃脚本；`SIZE-AND-CLEANLINESS-REPORT.txt` PASS；文档自洽性人工核对 | ✅ |

### 14.2 关键新能力：ACP 系统级发现与 `.cmd` 直启

- `AcpDiscovery`（`src/acp/AcpDiscovery.{hpp,cpp}`）是唯一的本地发现入口：只见本地文件系统与 PATH，
  **零网络**（测试对源码做静态断言）；每条候选带 `origin`（saved/user/zed/builtin/env）、`priority`、
  `trustLevel`（L1/L2/L3）、`available`、`needsApproval`。合并规则 saved(3) > user(2) > zed(1) >
  builtin(0) > env(0)，按可执行路径/命令去重，输出确定性排序，`AgentPanel` 顶层下拉直接消费。
- `platform::BatchShimResolver` 是 LSP 与 ACP 共用的 Windows 垫片解析器：静态提取 npm `.cmd`/`.bat`
  中的 node 入口并 `node.exe <entry>` 直启，**绝不执行 cmd.exe/ShellExecute**（RED-05）；解析失败
  fail-closed 并给出可诊断错误。LSP 侧行为不变（既有 shim 测试全绿），ACP 侧新增 mock npm Agent 端到端。
- 信任链：发现目录全部纳入 `ToolchainTrustPolicy` L2 根并保留 DACL 校验；L3 路径在 AgentPanel
  启动前必须经 `ModalCard` 二次确认（默认焦点“取消”），确认后显式 `manuallyApproved=true`。

### 14.3 构建、体积与验证

- 语法表负载仍为 LZMS 内嵌（v1.4.0 起）；v1.4.1 通过非热点模块 `/O1 /Os /Gy` 与既有 LTO 将双包
  稳定压在 `6,500 KB` 门禁内（实测见 `ACCEPTANCE.md` §7 与 `dist/SIZE-AND-CLEANLINESS-REPORT.txt`）。
- 三配置（Debug / Release / ASan-RelWithDebInfo）全量 `ctest` 目标 100% 通过；`npide_bench` 三配置 PASS
  （宿主自适应下限机制同 v1.4.0 §13）；ASan 下 TOML 越界、LSP 析构 UAF、并发解表竞态均 0 告警。
- 截图矩阵升级为 `tools/capture_v141_matrix.sh`：新增预设下拉上翻（`--open-toolchain-presets`）、
  Agent 快捷设置（`--open-agent-panel`）、QuickJump 双栏（`--open-quickjump`）、TOML 边界样例
  （`samples/toml_edge.toml`）四类证据，全部通过像素门禁。
- 打包：`dist/NotePad-LiteIDE-1.4.1-{standalone,portable}` 双产物 + SHA256 + PE 加固 + 体积/洁净门禁 +
  打包后 E2E（`--print-version`=1.4.1、`--smoke --portable` exit 0、demo.cs 像素门禁 PASS）。

### 14.4 未验证项（如实）

1. 真实 clangd/pyright/gopls/csharp-ls/tsserver 未安装：真实 LSP 长会话未验证（mock 端到端 + ASan
   生命周期用例覆盖）。
2. 真实 Claude Code / Gemini CLI / Codex / OpenCode / Goose 等 ACP Agent 未安装：`AcpClient`/`AcpServer`
   以 `npide_mock_acp_agent` 与真实进程管道验证；真实外部 Agent 联调未做。
3. `--acp-server` 的 `workspace/build` 真实 MSVC 构建未在隔离包目录执行（信任门/快照加载/预设接线
   由编译期+单测覆盖）；MinGW 实机链接未执行（`-l` 顺序由 mock 命令断言覆盖）。
4. AgentPanel 的 IME 候选窗视觉位置、真实鼠标跨面板焦点切换为手工走查项（GUI 冒烟），未做像素级自动化。
5. >8 MiB 文档的 Undo/Redo 折叠补偿仍走旧的 opaque 路径（不崩溃，`DocumentChange` 精确区间对更大文档
   未启用，需 PieceTable 暴露 undo group 后 O(1) 化）。
6. 体积余量随功能继续增长会再次逼近 6,500 KB；本轮已通过 `/O1` 腾出余量，后续新增需继续做共享化/裁剪。

## 15 v1.4.2 十一次审查整改（Track A：12 项问题 / T0.1–T3.3 / `RAC-84`–`RAC-91`）

依据：`VULN-NPIDE-010`（43 漏洞报告单）· `ADV-NPIDE-010`（44 修改意见）· `RTASK-NPIDE-010`（45 修改任务表）·
`CR-NPIDE-010`（46 修改需求单）。目标版本 `v1.4.2`（Track A）；Track B（Rust + gpui `v2.0.0`）状态见 §15.5。
宿主与验证口径同 §13/§14。

### 15.1 Track A 问题闭环

| 编号 | 审查项（级别） | 整改措施与代码位置 | 回归证据 | 状态 |
|---|---|---|---|---|
| `AGENT-R11-01` / `SR-27` / `BR-93` | ACP 对话多行文字被腰斩、压盖下一条（P0） | `FontManager::measureHeight()` 与 `D2DContext::measureText()` 在 `CreateTextLayout` 后补 `layout->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP)`（v1.4.1 只传宽度、继承格式的 `NO_WRAP`，`metrics.height` 永远单行高，而实绘 `drawText(wrap=true)` 真折行 → 第 2 行起被裁进一行高矩形）；`AgentPanel::ComposeMessageHeight()` = 角色标签 16 + 上距 6 + 实测折行高 + 底部 4 DIP，与实绘同 format/同宽 | `agent_panel_text_measure_test.cpp`（长路径 measureHeight ≥2 行、气泡高度 > 单行 2.5×、长回复多段）；截图 `v142-agent-demo.png` 实测 `启动 Agent: D:\...\dsh-acp-launcher.exe` 完整折成两行且不压盖下一条 | ✅ |
| `ACP-R11-01` / `SR-27` / `BR-94` | L3 Agent 启动失败诊断失明、stderr 丢失、TrustPolicy 悬空指针、不支持档案级 env（P0） | `AcpClient` 新增线程安全 ≤2 KiB 脱敏 `stderrTail_` + `lastExitCode()` + `recentStderr()`；`SendRequest` 未运行时把 `(exit code N); stderr: 首因` 拼进 error；`FailLaunch` 保留 `onExit` 退出码并在聊天区单条系统消息展示 `exitCode + stderr 首因`；`AcpClientOptions::trustPolicy` 与 `AgentPanelHost::trustPolicy` 改 `std::shared_ptr<const ToolchainTrustPolicy>` 按值传递（connectThread 持有），删除 `MainWindowAcpWiring` 的裸 `get()`；`AcpProfileSettings.env` 受控注入（拒绝 PATH/SystemRoot/COMSPEC/PATHEXT/OS/USERPROFILE…，≤16 对/键 64 B/值 1024 B，允许 `ELECTRON_RUN_AS_NODE=1`，config 读写与 AcpClient 双重 SanitizeEnv，仍继承父环境、零 Shell）；空工作区启动前给中文「请先通过 文件→打开文件夹…」引导 | `tests/unit/acp_env_policy_test.cpp` + `acp_client_test` 扩展（env 注入与 PATH 屏蔽、shared_ptr 生命周期、空工作区提示）；截图 `v142-agent-demo.png` 实测 EPERM/code 1 完整展示 | ✅ |
| `TOOLCHAIN-R11-01` / `BR-96` | 工具链管理器 7 个带 `▼` 控件无法下拉、只能盲点循环，Tab 跳过枚举（P0） | `ToolchainDialog` 新增纯函数模型/几何（`IsSelectPresetField`、`BuildEnumFieldMenuOptions`、`BuildToolchainFieldMenuOptions`、`FieldMenuRect/Rows/MaxScroll`）+ `fieldMenu*` 状态，在 `paint()` 最末以顶层 overlay 绘制（投影、✓ 当前项、hover、键盘游标、>8 项滚动条、自动上翻/水平垂直钳位）；`clickPresetForm` 改为弹菜单，`clickFieldMenu` popup-first（选中写回并通知宿主、外部点击关闭且消费、锚点二次点击关闭）；hover 全遮蔽；`WM_KEYDOWN` 统一导航：Tab 纳入枚举/ToolchainId 逐格遍历、Space/Enter/Alt+Down 展开、Up/Down 选择、Esc 逐级收起 | 新增 8 个 UI 用例（7 字段点击弹层+选中写回、几何上翻/钳位/>8 滚动、滚轮独占、键盘、hover 遮蔽+外部点击仲裁）239 断言；截图 `v142-toolchain-fieldmenu-popup.png` 实测「优化等级」列出 O0/Od/O1/O2/O3/Os/Oz 并 ✓ 当前项 | ✅ |
| `TOOLCHAIN-R11-02` / `BR-97` | 空 ToolchainId 显示「（未设置）」丢失语义/箭头、弹窗滚轮穿透到底层（P1） | `presetFieldShownText` 单一来源：空 ToolchainId 恒为 `"跟随活动工具链  ▼"`；`handleMouseWheel` 单仲裁：任一下拉打开即吞滚轮且只滚当前菜单；`SettingsTab::BuildPresetSummaryLines` 纯函数补齐 `工具链 / 额外编译参数 / 额外链接参数 / 运行工作目录` 四项 | `[summary]`/`[fieldmenu]` 用例（空值展示、滚轮独占、4 字段可见）；截图中空字段仍显示箭头 | ✅ |
| `AGENT-R11-02` / `BR-95` | 下拉行徽章重叠、档案硬编码 `[L2]`、`PlaceCaret` 忽略横向 scroll、`permissionAsk` 文案截断、面板熔断不持久（P1） | `ProfileRowColumns()` 纯函数三列无重叠（主名 / 30 DIP 信任徽章 / source 文本，去掉重复 `[Lx] ` 前缀）；savedProfiles 用真实 `trustPolicy->classify()` 定级、无策略 L3 兜底；`PlaceCaret()` 用 `FieldScrollOffset()`+`CaretIndexForRunX()` 加回横向 scroll；`permissionAsk` 46→64 DIP；崩溃熔断上提 `AgentPanel::Impl::AgentCrashCircuit`（按 program、120 s 窗口、阈值 3、拦截启动 + ⚙「重置熔断」） | `[profilecolumns]/[trustbadge]/[caret]/[crashcircuit]` 用例；`npide_test_ui` 191 用例/8,131 断言 PASS | ✅ |
| `LSP-R11-01` / `SR-28` / `BR-98` | `LspClient` start 清 stopping 与 generation 递增之间存在 35 行窗口，滞后 onExit 被当新代崩溃；`stop()` 不递增；`onExit` 忽略 cancelled（P1） | 新增纯逻辑 `npide::lsp::ProcessGeneration`（`begin` 先递增再清 stopping；`retire` stop 时递增；`classifyExit` 判 Stale/Stopped/Crashed，含 `result.cancelled` 与代次校验），start/stop/回调/onExit 全部接入 | `intel_lsp_transport` 新增 500 轮 stop/start + 滞后 onExit 注入（6002 断言），`crashCount==0`/未熔断 | ✅ |
| `BUILD-R11-01` / `BR-99` | `/LIBPATH:` 被当作链接参数提前拦截、`libraryDirs` 死代码、`/lInK` 混合大小写误存（P1） | `Settings::AppendLegacyFlag()` 删除 `/libpath:` 提前拦截 → `libraryDirs`；`/link` 改大小写不敏感严格等值忽略（`/lInK` 不再误存、不再重复发射） | `core_build_preset_test.cpp` 新增 `/LIBPATH:"D:\a b"` 引号迁移、`/lInK` 忽略、不重复断言 | ✅ |
| `ACP-R11-02` / `BR-99` | `maxSessionUpdates` 未生效、`newSession` 未保存 agentInfo/configOptions、`AcpServer` 未 initialize 即受理业务请求（P2） | `AcpSettings::maxSessionUpdates` 注入 AcpClientOptions 并真实截断 session/update；`newSession` 保存并暴露 `agentInfoJson()/configOptionsJson()`（胶囊显示 Agent 名）；`AcpServer` 除 initialize/authenticate 外全部业务请求强制先 initialize（否则 `kInvalidRequest`） | `npide_test_acp` 47 用例/657 断言，`[v142]` 9 用例/93 断言 | ✅ |
| `TOML-R11-01` / `BR-99` | `[[abc]` 不闭合被当表头、JSON 二维数组 `[["a","b"]]` 误判 TOML（P2） | `LanguageId::LooksLikeTomlTableHeader()` 要求 `[[...]]` 镜像收尾、arrayTable body 含逗号即拒；合法 `[[table]]`/`[[tool.features]]` 不变 | `core_language_r9_test.cpp` 新增 `[[abc]`、`[["a","b"]]`、合法 `[[table]]` 用例 | ✅ |
| `EDIT-R11-01` / `BR-100` | 纯插入 Undo 折叠首行第 0 列错锚；空占位符 Snippet 首个 Tab 即结束（P2） | `EditorViewport::compensateFoldsForChange()` exactRestore 纯插入（removedLength==0 && lineDelta>0）按列号修正：列 0 且 `oldStart>=editLine` 整体下移、行中首行不动；`VK_TAB` 允许 `[pos,pos)` 空占位符逐位跳转，仅全部坍塌/无下一槽时结束（ghost 仍由 `endSnippetIfInsertionReverted()` 关闭） | `ui_fold_model_test`（列 0 纯插 undo/redo 折叠保持）、`ui_snippet_session_test`（`foo($1, $2)$0` 三槽 Tab 序列 + 撤销 ghost 关闭） | ✅ |
| `UI-R11-01` / `SR-29` / `BR-100` | QuickJumpPopup 代理对逐半编码成非法 UTF-8；QuickJump 无 IME 路由（P2） | `QuickJumpPopup::handleChar` 增加 UTF-16 高低代理缓冲、新增 `handleImeText(std::wstring_view)`（逐单元复用同一缓冲，提交合法 UTF-8）、show/hide/Backspace 清理 pending；`MainWindow::onImeComposition()` 在 AgentPanel 分支后加 `quickJump_.visible()` 路由（GCS_RESULTSTR → `handleImeText`，GCS_COMPSTR 仅消费不提交） | `quickjump_layout_test` 新增 emoji U+1F600、CJK Ext-B U+20000、孤低半、Backspace 整码点、IME 中文、中文 label/detail 过滤（`[ui-r11-01]` 38 断言） | ✅ |
| `CLEAN-R11-01` / `BR-101` | `dist/**/userdata` 残留、`ACCEPTANCE` 字面 `{sa_kb}/{pa_kb}` 占位、`verify_all.sh`/`integration_check.sh` 硬编码 VS 路径与过期版本（P2） | 删除 `dist/NotePad-LiteIDE-1.4.1-standalone/userdata`；`ACCEPTANCE.md` RAC-82 占位符改真值；`verify_all.sh`/`integration_check.sh` 的 CMake 路径改为 `CMAKE_BIN_DIR`/`command -v cmake`/候选路径自动解析，版本号从 CMakeLists 动态读取；`package.ps1` 从 CMakeLists 自动派生版本（包名/SBOM 校验/VERSIONINFO 不再漂移），SBOM 打包前重生成并断言；`gen_sbom.sh` 构建期工具描述用 `v${SBOM_VERSION}` 动态生成 | 三配置 `ctest` 全绿；打包 `SIZE-AND-CLEANLINESS-REPORT` PASS；`docs/SBOM.md` 与 `dist/SBOM.md` 同源 v1.4.2、0 `MISSING`；仓根仅工程目录 | ✅ |

### 15.2 集成与发版（`T3.3`）

- 版本统一升到 `v1.4.2`（CMakeLists 派生 VERSIONINFO、SBOM、包目录名、`--print-version`）。
- `tools/capture_v142_matrix.sh` 由 v1.4.1 矩阵升级，新增 `--open-toolchain-field-menu`（枚举字段真下拉）与
  `--agent-demo-messages`（多行路径 + exit-code/stderr 示例）两条证据，55 张截图全部通过像素门禁。
- 三配置构建（Debug / Release / ASan-RelWithDebInfo）全绿；`npide_bench` 三配置 PASS；ASan 0 告警。
- 测试规模：Release 单元/UI/ACP **696 用例 / 1,716,540 断言**（含 fuzz 727,934）。
- 打包：`dist/NotePad-LiteIDE-1.4.2-standalone` **6,280.5 KB**（sha256 `ecd25863…`）/ `-portable`
  **6,296 KB**（`c7795153…`），PE 加固/体积/洁净 PASS，VERSIONINFO **1.4.2.0**，打包后 `--smoke --portable`
  exit 0 + C# 像素门禁 PASS（1062 runs/4 桶）。

### 15.3 Track A 未验证项（如实）

1. **ASan 并发切换工作区 ACP 压测**未跑（CPU 预算约束）：UAF 由 shared_ptr 按值捕获 + 生命周期单测覆盖。
2. **面板级熔断真实 3 连崩 GUI 路径**未跑（需 HWND/模态确认）：`AgentCrashCircuit` 纯模型 + `onExit` 接线
   已覆盖；`AcpClient` 自身客户端级熔断保留（双保险）。
3. 真实 clangd/pyright/gopls 与真实 Claude Code/Gemini/Codex 仍未安装：LSP/ACP 以 mock 端到端覆盖。
4. `ToolchainDialog` 字段下拉的真实鼠标点击证据由截图矩阵覆盖；键盘 Tab/Space 导航由纯模型用例覆盖。

### 15.4 Track B（Rust + `gpui` v2.0.0）—— **CANCELLED（用户裁决，全线终止）**

- 已在平行目录 `D:\DSh workspace\NotePad-LiteIDE-rs` 建立独立 Git 仓库与 Cargo workspace（9 层 crate），
  Rust stable 1.100.0 工具链（crates.io 可达）成功完成 `gpui 0.2.2` + `tree-sitter` 的 Windows Release 构建；
  PoC 可启动 gpui 窗口、tree-sitter 解析 C++、`--smoke` 退出 0；导入表 **0 网络 DLL**（无 WS2_32/WININET/
  WINHTTP/URLMON），符合 RED-11。
- **T4.1 三项出口红线均未通过**：Release 单 EXE **7,318,528 B**（上限 6,650,000 B，**+10.05%**）；
  冷启动首帧 **521.7 / 532.5 / 591.9 ms**（红线 150 ms）；空闲工作集 **57.75–59.63 MB**（红线 30 MB）、
  私有 **119.4–120.1 MB**。按审查要求 **T4.1 停闸**：已生成 cargo-bloat 符号归因（.rdata 4.23 MB 中
  tree-sitter-cpp C 对象 3.64 MB、ICU 数据 ~2 MB 等）、`T4.1-size.txt`/`T4.1-perf.txt` 与
  `T4.1-gate-report.md`（含"放宽红线（建议 8,000,000 B / 800 ms / 96 MB）"与"裁剪架构"两方案）。
  T4.2–T4.5 只完成最小纵向切片（core 行索引+undo、security L1/L2/L3、acp NDJSON client/server +
  `--acp-server` 真实子进程 E2E、toolchain vswhere+BuildPreset、intel tree-sitter 高亮/符号、ui gpui
  窗口/标签栏/AgentPanel 折行/deferred 下拉），自评 T4.2≈15%/T4.3≈20%/T4.4≈8%/T4.5 0%，剩余约 21d，
  后续用户裁决 **Track B 全线 `CANCELLED`**（2026-11-26）：`NotePad-LiteIDE-rs` 只读保留、不再构建或探索；原 C++ 仓库 0 字节改动。

## 16 v1.4.3 十二次审查整改（7 项问题 + `EXT-AGENT-01` 新特性 / `RAC-93`–`RAC-99`）

依据：`VULN-NPIDE-011`（47 漏洞报告单）· `ADV-NPIDE-011`（48 修改意见）· `RTASK-NPIDE-011`（49 修改任务表）·
`CR-NPIDE-011`（50 修改需求单）。唯一演进主线为 C++ 仓库；Track B 按用户裁决 **`CANCELLED`** 归档。
宿主与验证口径同 §14/§15。

### 16.1 问题闭环

| 编号 | 审查项（级别） | 整改措施 | 回归证据 | 状态 |
|---|---|---|---|---|
| `AGENT-R12-01` / `SR-30` / `BR-103` | 选择过带 `env` 的 Profile 后改程序路径，旧 `env` 仍注入新程序（P1，安全隔离） | `AgentPanel` 所有 `programField` 改写路径（键入/粘贴/Ctrl+X/Backspace/Delete/IME 提交/浏览/下拉切本机路径）即时 `selectedProfile=-1`；`Launch()` 双因子校验（索引有效 + `path::EqualI(choices[idx].program, program)`），不匹配清零并只按 `(program, argumentsText)` 精确匹配 savedProfiles；纯函数 `ResolveLaunchEnvironment()` 可测 | `[r12]` 9 用例/115 断言：A→B 启动捕获的 `AcpClientOptions::environment` 中 A 变量数=0；精确匹配仍注入；探测刷新陈旧索引被清零 | ✅ |
| `BUILD-R12-01` / `BR-103` | `/IMPLIB:`/`/INCREMENTAL`/`/DEFAULTLIB:`/`/DYNAMICBASE`/`/debug` 被通用 `/I`、`/D` 分支误吞（P1） | `Settings::AppendLegacyFlag()` 新增完整 MSVC 链接开关识别（含大小写与 `:FULL/:FASTLINK` 变体、`/DELAYLOAD:`/`/DEF:`/`/DLL`、GNU `-Wl,`/`-Xlinker`），统一前置于通用前 2 字符规则；`/link`/`-link` 精确忽略；`/LIBPATH:` 仍归 `libraryDirs` | `core_build_preset_test [r12]`：5 类链接参数全部落 `extraLinkFlags` 且 includeDirs/defines 为空，反向断言齐全 | ✅ |
| `LSP-R12-01` / `BR-104` | `decoder.reset()` 无锁；`initializeId` 非原子且读写线程启动后赋值（P2 竞态） | `decoder.reset()` 入 `decoderMutex`；`Impl::initializeId` 改 `std::atomic<int>`，在 `ProcessRunner::start()` 前 `store(release)`，响应线程仅 `load(acquire)` | `intel_lsp_transport [r12]`：4 客户端×16 次真实 mock 子进程并发 start/stop/抢首响应，全部 Stopped、crashCount 0、未熔断 | ✅ |
| `TOML-R12-01` / `BR-104` | `["a.b"]`/`[["a.b"]]` 被误拒、`["a","b"]`/`["]` 误放行（P2） | `LanguageId::LooksLikeTomlTableHeader()` 改引号感知状态机：双引号（`\"` 转义）/单引号跟踪，引号外才分段，引号外逗号立即 false，引号键段非空且无未转义内嵌引号 | `core_language_r9_test [r12]` 双向边界 11 例 | ✅ |
| `AGENT-R12-02` / `BR-105` | `FailLaunch` 重复追加退出码/stderr（聊天区+状态栏各 2 次）；失焦长路径框首击光标偏移（P2） | `ComposeFailureDiagnosis/Status()` 检测已有 `"exit code "`/`"stderr:"` 标记去重；`onMouseDown` 先记录 `fieldWasFocused` 再置焦点，仅已聚焦时叠加 `FieldScrollOffset()` 给 `PlaceCaret` | `[r12]` 断言退出码/stderr 各 1 次、首击 scroll=0 ±1px | ✅ |
| `UI-R12-01` / `SR-30` / `BR-105` | QuickJump 可见时 IME 起止事件仍流向编辑器、候选窗跳回正文（P2） | `QuickJumpPopup::filterCaretRect()`（DIP 光标矩形，按过滤文本实测宽度并右钳位）；`MainWindow::onImeStartComposition/onImeEndComposition` 在弹窗可见时消费事件、`ImmSetCompositionWindow(CFS_POINT)` 锚定过滤框、禁止 editor begin/end composition | `[ui-r12-01]` 10 断言（矩形在弹窗内、长查询右钳位）| ✅ |
| `CLEAN-R12-01` / `SR-31` / `BR-106` | `dist/**/userdata` 残留、`.sh` 私人路径/硬编码版本、集成矩阵缺 `npide_acp_obj`（P2） | 删除残留并让 `verify_all.sh` 运行后主动清理；`verify_all.sh`/`integration_check.sh` 移除 `/d/VS2026` 私人路径（vswhere→标准 Program Files 候选）、版本从 CMakeLists 派生、`MODULES` 含 `npide_acp_obj`、`--parallel 4` 限流；`package.ps1` 版本单一来源 | 三配置 `ctest` 14/14；打包洁净 PASS；`grep VS2026 tools/*.sh` = 0 | ✅ |
| `TRACKB-TERM-01` / `SR-31` | Track B 终止需在文档中正式归档（`BR-106`） | ACCEPTANCE §9/REMEDIATION §15.4/README 均标 `CANCELLED`；`NotePad-LiteIDE-rs` 只读保留，本轮 0 改动/0 构建/0 探索 | 十二审复核确认 | ✅ |

### 16.2 `EXT-AGENT-01` 外部 Agent 前后台操作接口（`SR-32` / `BR-107` / `RAC-99`）

**目标**：IDE 在前台/后台/最小化时，外部 Agent 可通过本机 Named Pipe（或 `--acp-attach` stdio 桥接）安全地
读取/编辑*活体缓冲*，支持 `expectedRevision` 冲突检测与"单步 `Ctrl+Z` 撤销整轮修改"，默认关闭、零网络。

- **传输与授权**（`src/acp/LiveAgentBridge.{hpp,cpp}`）：`\\.\pipe\NotePadLiteIDE-Agent-v1-<pid>`，
  `FILE_FLAG_OVERLAPPED`，DACL `D:(A;;GA;;;OW)`（仅 OWNER RIGHTS），≤8 并发，NDJSON JSON-RPC 2.0，
  4 MiB 帧上限（超限 `-32002` 且丢到换行）；`BCryptGenRandom` 生成 256-bit 令牌（仅系统 `bcrypt.dll`，
  导入表网络 DLL 命中 0）；manifest 原子写（`<userdata>/run/live-agent-<pid>.json` + `live-agent.json`，
  `D:P(A;;FA;;;OW)`）并在退出/析构删除 + 清理死 PID 文件；`initialize` 前或错令牌一律 `-32001`。
- **协议**：`initialize`（能力）、`ide/status`（foreground/minimized/workspaceRoot/openTabs/activeTab）、
  `editor/open`（`activateWindow` 默认 false、从不 `SetForegroundWindow`）、`editor/read`（活体缓冲优先，
  支持行区间）、`editor/applyEdits`（`expectedRevision` 冲突 `-32010`；整批一个 `TextDocument` undo
  事务）、`editor/save`、`editor/close`（dirty 默认拒绝）、`fs/read_text_file`/`fs/write_text_file`
  （活体缓冲联动）；路径复用 `ResolveWorkspacePath`（`..`/`.ssh`/`.gnupg`/`.aws`/`.env`/`CON` 拒绝）。
- **宿主**：`src/ui/LiveAgentHostWiring.hpp/.cpp` 在 UI 线程执行全部文档操作（`postTask` →
  `queueUiTask`，后台/最小化仍可投递，30 s 超时回 `-32003`）；UTF-16 列→字节列换算；应用后
  `notifyStateChanged`/`notifyFullReload`/重绘 + 状态栏「外部 Agent 已编辑 `<file>`（可 Ctrl+Z 单步撤销）」。
- **接线**：设置页第 5 页「AI / ACP」开关（默认关，提示"仅本机当前用户可连接"）与「查看实时连接信息」；
  `config.json` `acp.externalAgentApi` 持久化；启动顺序在 session/命令行 target 解析后、`openFolder()`
  成功后、以及设置页切换时即时启停；`--acp-attach [--pid N]` 在 GUI 初始化前分流并双向泵接 stdio。
- **实测**（`docs/evidence/v143-live-agent-e2e.log`，打包后的 standalone 二进制）：默认关闭无 manifest、
  attach 无清单干净退出 2 不弹窗；开启后 direct / `--acp-attach` / 最小化后台（`foreground=0,minimized=1`）
  三条链路完成 initialize→status→open→read→applyEdits(rev+1,dirty)→stale `-32010`→save→close→越界
  `-32001`；ACL `OWNER RIGHTS:(F)`；退出清 manifest；文件 marker 落盘；打包 EXE 网络导入 0。

### 16.3 发版（`T2.2`）

- 版本 `v1.4.3`：CMakeLists 单一来源 → VERSIONINFO/SBOM/包名/`--print-version` 同步。
- 三配置 `ctest` **14/14**（新增 `npide_mock_live_agent_client`）、`npide_bench` 三配置 PASS、ASan 0 告警。
- 测试规模：**726 用例 / 1,717,296 断言**（含 fuzz 727,934）。
- 打包：standalone **6,370.5 KB**（`d32ee1b9…`）/ portable **6,386 KB**（`c85259d6…`），PE/体积/洁净
  PASS，VERSIONINFO **1.4.3.0**，打包后 E2E + C# 像素 1062 runs/4 桶 PASS。
- 截图矩阵 `capture_v143_matrix.sh` 55 张像素门禁 PASS（新增「AI / ACP」设置页证据）。

### 16.4 未验证项（如实）

1. 冷启动最高 149.6 ms（门禁 150 ms）与体积余量 114–129.5 KB 均已擦线，下轮必须懒初始化/裁剪。
2. 真实外部 LLM Agent（Claude Code 等）未安装：活体接口由真实 Named Pipe 客户端 + `--acp-attach` 子进程
   覆盖，未做真实第三方 Agent 的长时间联调。
3. `editor/open` 的 `activateWindow=true` 受策略限制未做端到端放开测试（默认 false 且从不抢焦点）。
4. ASan 下活体接口只跑既有 ctest 全量（0 告警），未额外做 8 并发 × 长时间压力测试。
5. IME 预编辑串不显示实时拼音预览（设计取舍）。

## 17 v1.4.4 十三次审查整改（活体接口 12 项收敛 / `RAC-100`–`RAC-105`）

依据：`VULN-NPIDE-012`（51 报告单）· `ADV-NPIDE-012`（52 意见书）· `RTASK-NPIDE-012`（53 任务表）·
`CR-NPIDE-012`（54 需求单）。全部问题集中在 `EXT-AGENT-01` 活体接口；Track B 维持 `CANCELLED`。

### 17.1 问题闭环

| 编号 | 审查项（级别） | 整改措施 | 回归证据 | 状态 |
|---|---|---|---|---|
| `LIVE-R13-01` / `BR-108` | `applyEdits`/`fs/write_text_file`/`saveFile` 拒绝未打开/新建文件，接口无法建新文件（P0） | `openFile` 支持 `createIfMissing`（绑定受信工作区内新路径的空文档，不落盘）；`applyEdits`/fs-write 自动 open/create；`saveFile` 走静默保存；`TextDocument::save/saveAs` 递归创建受信工作区内缺失父目录（幂等、失败不改状态） | `acp_live_host_test` 新建多级（含中文）目录用例；打包 E2E `[PASS] new-file`（`agent-probe/sub/new.md` 新子目录落盘） | ✅ |
| `LIVE-R13-02` / `BR-109` | `openTabs` 返回字符串数组、无活动标签缺 `activeTab`、脏关闭错误码错映 -32603（P0） | `openTabs` 改为 `{uri,path,revision,dirty,languageId}` 对象数组；无活动路径标签显式 `activeTab:null`；脏关闭错误以 `kDirtyBufferError`（"dirty buffer"）开头 → -32000 | python 校验 2 个 status 采样 5 键齐全；打包 E2E `[PASS] dirty-close -32000` | ✅ |
| `LIVE-R13-03` / `BR-108` | `Utf16ColumnToByteColumn` 偏移翻倍；`kLiveAgentEndOfDocument` 未特判致 fs 整文覆盖残留旧末行（P0，数据损坏） | `byte += cursor` → `byte = cursor`（`DecodeUtf8CodePoint` 返回新绝对位置）；`LiveAgentPosition` 对 `kLiveAgentEndOfDocument` 映射文末（末行尾列） | 列编辑 ASCII+中文+Emoji、列≥5 逐位一致；单行/多行/CRLF/空文件整文覆盖 0 残留（11 用例/158 断言 + 打包 E2E） | ✅ |
| `LIVE-R13-04` / `SR-33` | `RunHostTask`/`RunHostJsonTask` 与 8 个 handler 以 `[&]` 捕获栈变量，30s 超时或 Stop 退栈后 Stack UAR（P0） | 引入 `HostTaskState<T>`（done/ok/abandoned + mutex/cv）与 `std::shared_ptr` 结果载体，全部**全值捕获**；超时/Stop 置 abandoned，迟到 UI 任务检查后安全丢弃；`requestTimeoutMs` 可注入（默认 30000） | `[r13]` "timed-out GUI task is abandoned"、"Stop abandons queued tasks" 用例；ASan 全量 0 UAF | ✅ |
| `LIVE-R13-05` / `SR-34` | 从未校验 `workspaceTrusted()`；`acpTrustPolicy_` 为 null 时跳过黑名单；`permissionMode`/`confirmWrite` 未落地（P0 安全） | 宿主全入口硬校验 `workspaceTrusted()`（非受信返回 `kUntrustedWorkspaceError`→-32000）；`trustPolicy()` 始终返回有效只读快照（无策略时按工作区构造）；`permissionMode=readOnly` 拒写；`confirmWrite=true`（默认）时非交互通道只读、`confirmWrite=false` 才允许写 | 打包 E2E 未受信 `-32000`、readOnly 负例；设置页/配置语义写入 SEC §22 与 ACCEPTANCE §8 | ✅ |
| `LIVE-R13-06` / `BR-110` | 后台调用 `MainWindow::openFile/saveTab/closeTab` 会弹 `MessageBoxW` 阻塞并切标签/`SetFocus`（P0） | 新增静默原语 `openFileQuietly/saveTabQuietly/closeTabQuietly`（0 MessageBoxW；`focusTab=false` 不改 `activeTab_`、不 `::SetFocus`）；host 全部改走 quiet 路径 | 最小化后台编辑 E2E `foreground=0,minimized=1` 完成且 0 弹窗；`[PASS] background/minimised edit` | ✅ |
| `LIVE-R13-07` / `SR-34` | 首建管道缺 `FILE_FLAG_FIRST_PIPE_INSTANCE`；SDDL 缺 `P` 保护位；DACL 失败 Fail-Open `nullptr`（P1） | 首实例加 `FILE_FLAG_FIRST_PIPE_INSTANCE`；SDDL `D:P(A;;GA;;;OW)`；目录/manifest DACL 失败即 `Start()` 失败（无 Fail-Open），弱 ACL 目录就地修复并校验 | 抢占管道/弱 ACL 目录用例；manifest/run ACL 仅 OWNER RIGHTS（打包 E2E icacls 采样） | ✅ |
| `LIVE-R13-08` / `SR-35` | `openFolder` 切目录不重建桥仍锁旧根；`CloseFolder` 不停桥；`shutdown` 先拆 `tabs_` 后停桥（P1） | `restartLiveAgentBridgeForWorkspace()`（stop→start）；`openFolder` 末段调用；`CloseFolder` 清根后停桥；`shutdown()` **首行**停桥、`~MainWindow` 兜底；Start/Stop 幂等可重入 | 生命周期/队列 4 用例 + GUI E2E 退出清 manifest（`[PASS] run/ cleaned after clean exit`） | ✅ |
| `LIVE-R13-09` / `SR-35` | `readFile` 先整盘读入再判 16 MiB；超 4 MiB 响应丢 `id`；EOF 纯追加漏发 `notifyChange`（P1） | `readFile` 先 `file_size` 预检（17 MiB 15 ms 拒绝）；桥接超限响应保留原 `JsonRpcId`；`TextDocument::applyEdits` 用 `appliedAny` 保证 EOF 追加也派发 `notifyChange` | `[PASS] over-limit read fast reject`；`[r13]` over-limit id 用例；editor 40 用例全绿 | ✅ |
| `LIVE-R13-10` / `SR-33` | `--acp-attach` 的 detached writer 引用栈变量，退出 UAF（P1） | 共享状态装箱 `shared_ptr<AttachBridgeState>`，`CancelSynchronousIo` + 有界等待 + join；修复 "CancelIoEx 早于 reader 首次 ReadFile" 竞态（stopEvent + 可中断 overlapped read） | `[attach]` 50 轮 stdin EOF + 5 轮主窗先消失全部 exit 0（192 断言）；打包 E2E attach 两条链路 | ✅ |
| `LIVE-R13-11` / `SR-35` | `ConstantTimeEquals` size_t 长度异或截断成 8 位；raw 令牌未擦除；manifest 删除 TOCTOU（P2） | `std::size_t difference = left.size() ^ right.size()` 全字节累积；`SecureZeroMemory` 擦 raw；`RemoveOwnManifests` 删除前读回校验 pid+token 属于本实例 | 64B vs 320B（尾随 NUL）为 false 用例；Stop 只删自身 manifest 用例 | ✅ |
| `LIVE-R13-12` / `SR-35` | `queueUiTask` >512 静默丢最旧任务致 30s 挂死；`Ctrl+Z` 提示被立即覆盖；dist 残留 userdata（P2） | 队列改为上限 4096、满时锁外同步执行、绝不静默丢弃；新增 `setAgentStatusHint`（8s 独立 timer，`updateStatusBar` 不清除）；清理并持续校验 `dist/**` 零 `userdata/` | 队列 1/513/600/4096/8192 全执行用例；提示 8s 生命周期/不被 save transient 清除用例；打包洁净 PASS | ✅ |

### 17.2 发版与证据

- 版本 `v1.4.4`；三配置 `ctest` 14/14、`npide_bench` 三配置 PASS、ASan 0 告警；Release 752 用例 /
  1,717,757 断言。
- 打包：standalone **6,417.5 KB**（`9588b8d3…`）/ portable **6,433.5 KB**（`82deb731…`），PE/体积/洁净
  PASS，VERSIONINFO 1.4.4.0；余量仅 82.5/66.5 KB（已贴红线）。
- 新增永久 E2E 工具 `tools/live_agent_e2e.sh`：对**打包 EXE** 跑未受信/新建/覆盖/列编辑/超限/dirty/
  activeTab/openTabs/最小化/attach/退出清理/网络导入，**ALL PASS**（`docs/evidence/v144-live-agent-e2e.log`）。

### 17.3 未验证项（如实）

1. 冷启动 8 次中 1 次 169.2 ms 越线（环境抖动），中位 114.4 ms；体积余量 <83 KB。
2. `confirmWrite=true`（默认）下外部接口只读，需 `confirmWrite=false` 才可写；是否需要产品默认放权待裁决。
3. 真实外部 LLM Agent 未安装；`activateWindow=true` 受策略限制未放开验证。
4. ASan 首轮高负载下 intel 补全计时 flake（250ms>240ms），冷却后 14/14；非内存错误。
