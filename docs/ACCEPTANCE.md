# NotePad-LiteIDE 验收记录

文档编号：`ACC-NPIDE-001` · 版本：`v1.2.0`（GUI 美化 + 七次审查真实多语言高亮/引用感知修复版） · 实测日期：2026-11-25
基线文档：`REQ-NPIDE-001` / `SOW-NPIDE-001` / `SEC-NPIDE-001`
整改依据：`VULN/ADV/RTASK/CR-NPIDE-001`（首期）· `...-002`（二次）· `...-003`（四次）· `REQ/SOW/SEC-NPIDE-UI-001`（GUI 美化专项）· `...-004`（五次）· `...-005`（六次）· `...-006`（七次）

宿主机：Windows 11 `10.0.26200` / AMD Ryzen AI 9 HX 370 / RTX 5060 Laptop + Radeon 890M / VS 2026 MSVC 14.51 / Windows SDK 10.0.26100

> 数据来源：`docs/evidence/archive/v103_ctest_release.log` 全量回归、`docs/BENCHMARK.md`、`docs/CORE-PERF.md`、
> `docs/BUILD-PERF.md`、`docs/LSP-VERIFICATION.md`、`docs/SEC-CODE-AUDIT.md` 与 `ctest` 日志。

## 0 结论摘要

| 维度 | 结论 |
|---|---|
| Release 产品形态 | v1.2.0 实测启动 **78.7–89.7 ms**、空闲工作集 **18.4–18.7 MB**、私有内存 **31.5–34.5 MB**（门槛 <150 ms / <30 MB） |
| 真 Mica（DirectComposition） | 已实现，`NPIDE_RENDERER=composition` 显式启用（启动约 214–244 ms / 私有约 58 MB，故非默认） |
| 测试 | Debug / Release / ASan 三配置 **9/9 测试目标 100% 通过**（含 `npide_test_ui`），约 369 个用例、170 万条断言（证据：`docs/evidence/v112_ctest_*.log`） |
| 安全 | 8 项漏洞全部修复并有自动化回归；Fuzz 14.1 万轮 ASan 0 报告；`SV-03/11/12` 自动化 |
| 双产物 | v1.2.0 独立构建：standalone `e1b84236…` / portable `702226e5…`（SHA256 不同）、PE 审计 PASS、VERSIONINFO 1.2.0.0（`dist/PACKAGING-SUMMARY.txt`） |
| 交付卫生 | `tools/clean_workspace.ps1` + 交付前净化；`dist/` 含双产物 zip、SHA256、PE 报告 |

## 1 首期审查整改回归矩阵（`RAC-01` ~ `RAC-14`）

| 编号 | 关联 | 验收场景与实测 | 结论 |
|---|---|---|---|
| `RAC-01` | `VULN-01`/`SR-01` | `--self-test-single-instance`：`rounds=20/20`、`stop_max_us≈493–782µs`（原稳定 2000ms 卡顿消失）、`paths_received=40`、`uaf=0`；`CreateNamedPipeW` 已带 `FILE_FLAG_OVERLAPPED` + 当前用户 SID DACL；`PipeContext` shared_ptr 生命周期；入队 ≤64 且过 `PathSanitizer` | ✅ PASS |
| `RAC-02` | `VULN-02`/`03`、`SR-02`/`03` | 注入伪造 `VSINSTALLDIR`/`WindowsSdkDir`/`exeDir` 后 L1 根不含伪目录、伪路径全部 L3；L2 Junction/逐级 ACL：`root(safe)/mid(Everyone 写)/deep` → L3，恢复 ACL → L2；未签名伪造 `vswhere.exe` → L3，真实微软签名 vswhere → L1；`ACCESS_ALLOWED_OBJECT_ACE` 无/单/双 GUID 三种合成 ACL 精确识别，ASan 0 越界 | ✅ PASS |
| `RAC-03` | `VULN-04`/`SR-04` | 100 KB `aaa…c` 上 `(a+)+$`：findAll 2.19ms / findNext 1.89ms / replaceAll 1.99ms；`(a+)+b` 0.19ms；全部 <50ms 中止并返回“防回溯保护”提示；普通正则不受影响 | ✅ PASS |
| `RAC-04` | `VULN-05`/`SR-05` | 恶意 `.luarc.json` 的 `runtime.plugin`/`pluginArgs` 被强制置空且不下发；受限态不透传项目插件；L2（ACL 安全）mock `lua-language-server` 经 `discoverAsync` 发现并标 `[L2]`（11 断言） | ✅ PASS |
| `RAC-05` | `VULN-06`~`08`、`SR-06`~`08` | ProcessRunner 句柄白名单（`PROC_THREAD_ATTRIBUTE_HANDLE_LIST`）+ `requireJobObject`；**8 线程×50 轮=400 次并发带管道启动** 全成功、无 EOF 死锁、句柄偏差 ≤16；中文/`𠮷`/Emoji 路径全链路 0 乱码；`SE_DACL_PROTECTED` 原子覆写后保持 | ✅ PASS |
| `RAC-06` | `UI-DEF-01`/`BR-01` | 截图 `docs/screenshots/archive/v103-single-file.png`：行号 1–21 完整右对齐、随滚动同步、无裁切 | ✅ PASS |
| `RAC-07` | `UI-DEF-02`/`05`、`BR-02`/`05` | 单层现代标题栏（`SWP_FRAMECHANGED` 生效）、品牌 `NotePad-LiteIDE` 全称；面包屑盘符合并为 `D:\`、矢量文件图标（`</>` 折角页）非方块；200% 下品牌自适应隐藏、菜单/标签完整 | ✅ PASS（默认 hwnd 无 Mica 透色；真 Mica 为 opt-in） |
| `RAC-08` | `UI-DEF-03`/`04`/`06`、`BR-03`/`04`/`06` | TabBar/面包屑 DIP×dpi/96→`ClientToScreen`；弹层 `MonitorFromPoint`+`rcWork` 钳位；“关闭其他标签”逐一确认（取消即中断）；标签拖出拆窗（`ProcessRunner::launchDetached` + 草稿交接）；6+2 个定时器析构全清理；PhaseMark 已删除；125%/150%/200% 强制 DPI 截图（`archive/v103-single-file.png`、`archive/v103-dpi150.png`、`archive/v103-dpi200.png`）无重叠 | ✅ PASS（交互 E2E 建议人工走查） |
| `RAC-09` | `DEV-03`/`BR-09` | `tree-sitter-batch v0.11.1`（MIT，SHA256 锁定）接入；`.bat` 关键字/变量/标签高亮、标签面包屑、未闭合引号/括号诊断（`intel_batch` 6 用例/56 断言）；截图 `archive/v103-workspace.png`；`-isystem/path`、`-isystem=/path` 完整解析（4 形式单测） | ✅ PASS |
| `RAC-10` | `DEV-01`/`BR-07` | `release-standalone`（主题内嵌、无 `themes/`）与 `release-portable`（`portable.flag`+`themes/`）独立构建；两 exe SHA256 不同；`vswhere` 动态定位 generator/cmake/dumpbin；PE 报告系统 DLL 白名单过滤后非系统依赖为空 + `/loadconfig` 显示 Security Cookie 与 Guard CF 表 | ✅ PASS |
| `RAC-11` | `DEV-02`/`BR-08` | Release 连续 3 次 `--benchmark`（默认 hwnd）：启动 66.9/67.9/70.8ms；空闲修剪后工作集 15.9/17.1/17.2MB；私有内存 29.3/29.9/30.6MB。外部采样（空闲 6s 后）：见 `docs/BENCHMARK.md` | ✅ WS < 30MB 且启动 < 150ms |
| `RAC-12` | `DEV-04`/`BR-10` | `tests/fuzz/` 确定性模糊驱动：ASan 下 **141,171 轮**变异（PieceTable/TextCodec/SearchEngine/TsEngine/quoteWindowsArgument），**0 AddressSanitizer 报告**；ASan 全量 CTest 通过 | ✅ PASS |
| `RAC-13` | `DEV-04`/`BR-10` | SV-03：真实编译诱饵 `version.dll`/`dbghelp.dll` + 正对照（显式加载 marker=1），隔离 CWD/恶意 CWD 探测 marker=0；SV-11：HKCU\\Environment 7 项/系统环境 19 项 diff=0、notepad.exe FNV 哈希不变；SV-12：自身 PE 导入表 0 个网络 DLL；IME 自检 `delta={dx:0,dy:0}`、`imeAvailable=true` | ✅ PASS |
| `RAC-14` | `DEV-05`/`BR-11` | `tools/clean_workspace.ps1` 可一键清理 build*/_logs/_cache/测试残留；交付前已净化；`dist/` 含双形态 zip、`SHA256SUMS.txt`、PE 报告、`PACKAGING-SUMMARY.txt` | ✅ PASS |

## 1.1 二次审查回归矩阵（`RAC-15` ~ `RAC-18`）

| 编号 | 关联 | 验收场景与实测 | 结论 |
|---|---|---|---|
| `RAC-15` | `UI-NEW-01`/`BR-12` | 工作区模式多层子目录截屏 `archive/v103-workspace.png`：根节点与 `.git/_logs/build/cmake/dist/docs/resources/samples/src/tests/third_party/tools/.gitignore` 全部名称完整清晰、垂直居中、逐行对齐 | ✅ PASS（`RectF::FromXYWH` 修复 + 长名省略号） |
| `RAC-16` | `UI-NEW-02`/`BR-13` | 125%（`archive/v103-workspace.png`/`archive/v103-single-file.png`）与 200%（`archive/v103-dpi200.png`）：盾牌/错误圆点与文字间距 ≥4 DIP 零叠压；工具链超宽显示 `…`（125%：`MSVC 19.51.36260 x64 (VS 2…`；200%：`MSV…`）且与运行/编译按钮间距正常 | ✅ PASS（`drawTextEllipsis` + `drawLeft` 偏移） |
| `RAC-17` | `VULN-NEW-01`/`SR-09` | `--self-test-single-instance` 连跑 3 次 ×20 轮：stop_max 0.67–0.94 ms（<1 ms）、uaf=0、paths=40；`StopServer` 持锁 `CancelIoEx` 消除句柄复用竞态；三配置 CTest（含 ASan）全绿 | ✅ PASS |
| `RAC-18` | `DOC-NEW-01`/`BR-14` | （v1.0.2 历史里程碑；自 v1.1.0 起目标数为 9/9）Debug / Release / ASan 三配置 8/8 测试目标 100% 通过；`docs/screenshots/` 仅保留 `v103-*` 洁净新图（缺陷旧图 `ui-smoke-01.png` 与含空白文件树/硬截断的 `v101-*` 均已移除）；`dist/` 重签 v1.0.2 双形态独立包、PE 全 PASS、`SHA256SUMS.txt` 更新 | ✅ PASS |

## 1.2 四次审查回归矩阵（`RAC-19` ~ `RAC-25`）

| 编号 | 关联 | 验收场景与实测 | 结论 |
|---|---|---|---|
| `RAC-19` | `FUNC-R4-01`/`BR-15` | ① 发布包 `standalone` 首次运行（`--portable` 模拟 `%APPDATA%` 不可写降级）执行 `--open-settings`：rc=0，自动物化 `userdata/config.json`（1277 B 完整 schema），日志 `settings: OpenSettings at …`，**无 0x00000002 弹窗**；② GUI 打开失败文案按 0x2/0x5/目录分流，CLI 双引号提示仅 `FileOpenSource::CommandLine` 分支可达（代码级 + E2E 日志） | ✅ PASS |
| `RAC-20` | `FUNC-R4-02`/`BR-16` | 向物化 `config.json` 注入 `theme=light`、`fontSize=16` 后启动并退出重启：两项**完整保留**（不再被启动快照回滚）；`--self-test-config-lifecycle` 往返校验 `roundtrip=true`；编辑器保存 configFile 后热重载路径代码级 + 自检覆盖 | ✅ PASS |
| `RAC-21` | `VULN-R4-01`/`02`、`SR-10`/`11` | 注入 `recentFiles:[123,null,{"x":1},"D:/.invalid.cpp",""]` 后启动/建菜单/退出 **rc=0 不崩溃**；`recentFiles()` 仅返回合法项；大文件会话恢复截图 `docs/evidence/archive/v103-largefile-restore.png` 显示 `大文件保护模式` 且 Tree-sitter 降级 | ✅ PASS |
| `RAC-22` | `FUNC-R4-03`/`04`、`BR-17`/`18` | 手动浏览改走 `BuildManager::addManualToolchain`（`manuallyApproved=true`）；`toolchain.activeId`/`manualPaths` 持久化并在 `--self-test-config-lifecycle` 往返通过；预设按 MSVC/GCC 家族 Debug/Release 生成并透传（代码级 + 自检）；`--profile msvc --smoke` rc=0 | ✅ PASS（真实 L3 编译器点选建议人工走查） |
| `RAC-23` | `FUNC-R4-05`/`BR-19` | 无 `portable.flag` 传 `--portable`：日志 `config directory degraded: cli-forced-portable`，配置/日志落 `exeDir/userdata`（E2E 实测）；`--profile msvc` 启动 rc=0 并回显状态 | ✅ PASS |
| `RAC-24` | `UI-R4-01`~`03`/`BR-20`~`22` | 状态栏锚点改 `StatusBar::regionRect` 左缘 DIP→ClientToScreen→工作区钳位；面包屑 `buildPathPopupItems(pathIndex)` 逐层映射、目录项走打开/切换工作区（`openFolder`）；`closeTab` 调 `unwatchFile`、`SaveAll` 跳过只读并汇总（代码级 + 监听单测 + 截图核验） | ✅ PASS |
| `RAC-25` | `DOC-R4-01`/`BR-23` | （v1.0.3 历史里程碑；自 v1.1.0 起为 9/9）`--print-version`/`--print-help`/关于均输出 `1.0.3`；三配置 8/8 全绿；`docs/screenshots/v103-{workspace,single-file,dpi150,dpi200,settings}.png` 五图就绪；双产物 `4a0be6d6…`/`065ade15…` 独立、PE 全 PASS、VERSIONINFO 1.0.3.0 | ✅ PASS |

## 1.3 GUI 美化专项验收矩阵（`GUI-AC-01` ~ `GUI-AC-12`）

| 编号 | 关联 | 验收场景与实测 | 结论 |
|---|---|---|---|
| `GUI-AC-01` | `GUI-SYS-01`/`GUI-NFR-04` | `PointsToDip` 双倍缩放根因修复；100/125/150/200 四档实机截图（`archive/v110-workspace-dark.png`、`archive/v110-dpi150.png`、`archive/v110-dpi200.png`）文字/按钮/菜单/状态栏留白 ≥4 DIP，无溢字 | ✅ PASS |
| `GUI-AC-02` | `GUI-SYS-02`–`05` | 5 套内置主题截图（Soft Slate Dark / Warm Paper Light / High Contrast + 浅/暗基线）；主题 JSON v2 解析/Alpha 钳位/对比度兜底单测；`AnimationClock` 收敛即 KillTimer（代码级 + 自检） | ✅ PASS |
| `GUI-AC-03` | `GUI-TAB-01`–`02` | 自绘 `ThemedPopupMenu` 全量替换：顶部 8 菜单/标签右键/编辑右键/状态栏 3 选择器/Quick Fix；深色菜单截图 `archive/v110-.png`，`TrackPopupMenu` 在 src 清零 | ✅ PASS |
| `GUI-AC-04` | `GUI-TAB-03`–`05` | 欢迎页 `archive/v110-welcome-dark.png`；设置 4 子页 `v110-settings-{appearance,editor,intel,toolchain}.png`（主题色卡/字号滑块/开关/JSON 直达），任意修改即时原子写盘并热应用 | ✅ PASS |
| `GUI-AC-05` | `GUI-PNL-01`–`02` | 侧栏 200–460 DIP / 底板 110–60% 拖拽 + config 持久化；文件树截图 `archive/v110-workspace-dark.png`（缩进线/强调条/构建目录灰显/三快捷按钮/右键菜单回调） | ✅ PASS（拖拽尺寸持久化为代码级+配置字段回归） |
| `GUI-AC-06` | `GUI-PNL-03`–`05` | 输出/问题/搜索结果三子选项卡截图 `v110-panel-{output,problems,search}.png`；搜索悬停 400 修复、过滤药丸、错误码胶囊、命中高亮与汇总 | ✅ PASS |
| `GUI-AC-07` | `GUI-PNL-06` | 信任横幅暖琥珀 + accent 竖条；外部变更信息蓝 + 胶囊按钮，窄屏两级简写（（临时截图，交付目录不保留）、截图版） | ✅ PASS（外部变更横幅为调试触发截图） |
| `GUI-AC-08` | `GUI-DLG-01` | 工具链管理器全 D2D 三子区 `archive/v110-toolchain-popup.png`：卡片列表 L1/L2/L3 徽章/架构/活动态、Debug/Release 药丸 + flags、探测状态/刷新/设为活动/浏览添加 L3 | ✅ PASS |
| `GUI-AC-09` | `GUI-DLG-02`–`05` | 查找条 ChevronUp 修复+替换折叠+药丸截图 `archive/v110-findbar.png`；QuickJump 4 模式/IntelliSense 徽章/`1/N` 底栏/IFileOpenDialog(`FOS_NOCHANGEDIR`)/ModalCard（转到行/关于/快捷键/红绿 QuickFix diff，默认“取消”） | ✅ PASS（部分为组件自测 + 代码级，建议人工走查一次） |
| `GUI-AC-10` | `GUI-UX-01`–`05` | 叠加细滚动条（4↔10 DIP、不遮挡行尾）、波浪线/诊断悬停卡、状态栏 L1/L2/L3 圆点 + 构建脉冲 + 主次药丸、TooltipPopup（450ms/钳位/闲置 0 定时器）、焦点环与中文留白 | ✅ PASS |
| `GUI-AC-11` | `GUI-NFR-01`–`03` | Release 3 次 `--benchmark`：启动 78.7/89.7/83.6 ms（<150）、空闲工作集 18.4–18.7 MB（<30）；纯原生实现、无 WebView/Qt/网络 DLL、闲置定时器归零（`needsAnimation` 控制） | ✅ PASS |
| `GUI-AC-12` | 全部 14 域 | Debug/Release/ASan 三配置 **9/9 测试目标 100% 通过**（含新增 `npide_test_ui`）；`v1.1.1` 双产物独立包 + PE 审计 PASS + 版本资源 1.1.1.0（`dist/PACKAGING-SUMMARY.txt`） | ✅ PASS |

## 1.4 五次审查回归矩阵（`RAC-26` ~ `RAC-32`）

| 编号 | 关联 | 验收场景与实测 | 结论 |
|---|---|---|---|
| `RAC-26` | `FUNC-R5-01`/`BR-24` | 真实 `ThemedPopupMenu::show()` 路径：`npide_test_ui` `[popup]` 4 用例/45 断言（键盘选中跳过 separator、Esc、真实鼠标行点击、右外越界点击）全通过且 show 耗时 >30ms（不再循环前自毁）；capture `--click "24,54"` 实机点击「文件」菜单抓到 300×559 持久弹窗（`v111-menu-click-popup.png`）；150%/200% DPI 截图锚点正常 | ✅ PASS |
| `RAC-27` | `FUNC-R5-02`/`UI-R5-01` | 设置页真实输入路径：`[settings]` 6 用例/76 断言（4 子页 nav 切换、Mica/叠加滚动条开关、Tab 步进器 ± 与 1–16 钳位、筛选命中、滑块拖拽 8–28、打开 config.json、滚轮上界）；capture 真实点击生成 4 张互异子页截图（md5 全不同）；MainWindow 路由代码级（`onMouseDown` 最先路由 + 键盘 consume） | ✅ PASS（MainWindow 全窗级 E2E 建议人工走查） |
| `RAC-28` | `VULN-R5-01`/`SR-12` | `[dpi]` 1 用例/32 断言：合成 `WM_DPICHANGED`(144/192 + 栈上 `RECT*`) 下 `dpi==144/192`（≠1.5/2.0）、宽高等于 `GetClientRect` 真实像素（0<尺寸<10000）；空 hwnd/伪 pointer-bits/0 DPI 安全回退；ToolchainDialog 实测 1025×700 无微缩 | ✅ PASS |
| `RAC-29` | `FUNC-R5-03`/`04`、`BR-27`/`28` | `[composition]` 1 用例/12 断言：`ShouldRequestComposition` 中 `experimentalMica` 默认与 `NPIDE_RENDERER=composition\|hwnd` 最高优先语义；热重载补齐 themeName/mode/codeTheme/overlayScrollbars/侧栏底板宽高/设置页缓存（代码级 + 真交互回读 config 断言） | ✅ PASS（真 Mica 启动需支持 DirectComposition 的实机环境） |
| `RAC-30` | `UI-R5-02`~`04`、`BR-29`~`31` | Problems 面板右胶囊截图显示 `BuildPanel.cpp:412:28` 等短名+行列（`v111-panel-problems.png`）；150%/200% 面包屑尾字母完整（`v111-dpi150/200.png`）；文件树 Tooltip 接入与跨屏 DPI 刷新（代码级） | ✅ PASS |
| `RAC-31` | `DOC-R5-01`/`BR-32` | `tools/capture_v111_matrix.sh` + `gen_capture_config.py`（`json.dumps` 合法配置）生成 19 张截图；脚本断言：**4 个设置子页 md5 互异、浅色/高对比与深色互异、真实点击菜单弹窗存在、欢迎/DPI 图非空** 全部 PASS；ACCEPTANCE 版本/目标数/产物表已统一 | ✅ PASS |
| `RAC-32` | 全部 | 三配置 **9/9 测试目标 100% 通过**（`npide_test_ui` 17 用例/250 断言；ASan 0 报告）；`v1.1.1` 双产物独立哈希、PE 全 PASS、版本资源 1.1.1.0；发布包实机 E2E（菜单真实点击 + 设置子页 + 首次 config 物化） | ✅ PASS |

## 1.5 六次审查回归矩阵（`RAC-33` ~ `RAC-40`）

| 编号 | 关联 | 验收场景与实测 | 结论 |
|---|---|---|---|
| `RAC-33` | `FUNC-R6-01`/`BR-33` | `EditorViewport` 着色改为按 `!highlights.empty() && language != PlainText` 全量应用；截图 `v112-demo-cs.png`：C# 的 `using/namespace/record/async/var/#region/$插值/@逐字串/raw串` 全部着色，状态栏显示 C#；状态栏切语言改 `relayoutAndPaint()`（代码级） | ✅ PASS |
| `RAC-34` | `FUNC-R6-02`–`04`/`BR-34`–`36` | 新增 `tests/unit/intel_lexical.cpp`（C# 字面量/关键字含 `#region`、`@"C:\dir\"`、`"""raw"""`、`$"x{y}"`、`case "ok":` 不误染 Property；Rust 生命周期；Py 三引号；TS 模板串；YAML/TOML 键节与 `#` 注释；LanguageId 一致性 20 组）+ `tests/ui/ui_language_lexical_test.cpp` 5 用例；`.luarc.json`→Jsonc 双表一致 | ✅ PASS |
| `RAC-35` | `FUNC-R6-05`/`BR-37` | `BreadcrumbTracker::buildLexical` 提供 C#/Rust/Go/JS/TS 大括号块、Python 缩进、YAML 顶级键、TOML `[section]` 面包屑/折叠/大纲；`WorkspaceSymbolIndex` 放行非 TS 文件；`markdown_inline` 从 CMake/GenerateQueries/TsEngine 三处死链清理（grep 0） | ✅ PASS（启发式词法兜底，精度低于 Tree-sitter） |
| `RAC-36` | `FUNC-R6-06`/`BR-38` | 状态栏 3 选择器显式 `OpenTrigger::LeftClick`；`MenuBar`/MainWindow 区分鼠标/键盘触发（F10 实测）；`ThemedPopupMenu` 用 `GetKeyState` 校正首次释放、分隔线/禁用项保持打开；真实点击截图 `v112-statusbar-encoding-menu-popup.png`（254×210 编码菜单持久显示、UTF-8 勾选）+ `tests/ui/ui_popup_statusbar_triggers_test.cpp` 3 用例 | ✅ PASS |
| `RAC-37` | `UI-R6-01`/`SR-13` | 5 套内置主题 23 项 `code.syntax[]` 对 editorBackground 最小对比度：Notepad Light 4.59、IDE Dark 5.00、Soft Slate 4.74、Warm Paper 4.51、High Contrast **8.65**（≥7.0）；外部暗底坏皮肤自动提亮 ≥4.5；截图 `v112-demo-cs-contrast.png`（黑底高亮语法清晰）；`tests/ui/ui_theme_syntax_contrast_test.cpp` 4 用例/679 断言 | ✅ PASS |
| `RAC-38` | `FUNC-R6-07`–`09`、`UI-R6-02`/`SR-14`、`BR-39`–`41` | 设置页删除重复 chrome 命中（Tab/↓ 全遍历无死循环）；仅左键转发、右键无副作用、越界拖拽释放；筛选大小写不敏感且紧凑（搜 "mica"/"LSP"）；字体列表保留自定义；主题色卡回退 activeThemeName；预设联动完整管线；`ToolchainDialog` 自建字体绑定本窗 DPI（跨屏隔离实测主窗像素 hash 不变）；`tests/ui/ui_settings_a11y_test.cpp` 6 用例/125 断言 | ✅ PASS（MainWindow 级联动/真实双屏建议人工走查） |
| `RAC-39` | `UI-R6-03`–`04`、`DOC-R6-01`/`BR-42`–`44` | 5 套 v2 JSON 均含 `code`(14 键)+`syntax`(23 键)（导出器生成与 C++ 一致）；欢迎页/关于/CLI/日志统一 `v1.1.2`（截图 `v112-welcome-dark.png`）；`.cs` 与 High Contrast 真图就绪；ACCEPTANCE 日期/性能/9 目标表/归档引用已清洗 | ✅ PASS |
| `RAC-40` | 全部 | Debug/Release/ASan 三配置 **9/9 100% 通过**、ASan 0 报告；`v1.1.2` 双产物独立哈希、PE 全 PASS、VERSIONINFO 1.1.2.0；发布包实机 E2E（C# 高亮/状态栏菜单/设置页/首次 config 物化） | ✅ PASS |

## 1.6 七次审查回归矩阵（`RAC-41` ~ `RAC-50`）

| 编号 | 关联 | 验收场景与实测 | 结论 |
|---|---|---|---|
| `RAC-41` | `HL-R7-01`/`BR-45` | 移除 `treeSitterAvailable` 渲染门槛后，`capture_v120_matrix.sh` 对 `.cs/.py/.go/.rs/.js/.ts/.yaml/.toml/.sh/.sql` 截图执行 `tools/check_highlight_colors.py`（同色 run≥3、chroma≥60、≥4 强色相桶）：C#/Python/Go/Rust/JS/TS/YAML/TOML 均 PASS；`demo-cs` 实测 1062 runs/4 buckets；全灰负样本 FAIL（证明能抓 v1.1.2 灰图假 PASS） | ✅ PASS |
| `RAC-42` | `HL-R7-02`/`SR-15` | 9 门 MIT P1 Tree-sitter（python/go/c-sharp/bash/rust/javascript/typescript/yaml/toml，SHA256 锁定，`grammarAvailable` 实测全 true）+ LanguageId 27 语种 + `LanguageFromContent` shebang/XML/HTML + SyntaxRuleEngine 内嵌 22 套 JSON 规则 | ✅ PASS |
| `RAC-43` | `HL-R7-03`/`BR-46` | `LineStateCache`（64-bit 行状态、视口回看 5000 行）500 行多行注释/三引号/heredoc 连续着色；Go/Py/C#/Lua/YAML URL/Shell 特例单测（`intel_index_xref`/`intel_language_engine`）；`intel` 99 cases/2611 断言 | ✅ PASS |
| `RAC-44` | `HL-R7-04`/`BR-47` | `BreadcrumbTracker` 2 行块 `endLine=row`、单行函数不吞、YAML 缩进层级；`DocumentAnalyzer::foldRegionAt` + 非 TS 折叠填充；EditorViewport 折叠交互；`markdown-inline` 死链清理 | ✅ PASS |
| `RAC-45` | `XREF-R7-01`/`BR-48` | EditorViewport 120ms 同符号读写高亮（读写不同底框+滚动条刻度）、双源悬停卡、SignatureHelp、CodeLens `N refs`、Alt+F12 Peek、Ctrl+Hover/Ctrl+Click；`onQuickFixRequested` 恢复；`ui_xref_editor_test` 5 cases | ✅ PASS（LSP 端到端需真实 server，本机未安装） |
| `RAC-46` | `XREF-R7-02`/`BR-49` | Shift+F12 跨文件引用合并（本文件+LSP+索引按文件分组进 SearchResults）、`.`/`->`/`::` 空前缀成员补全、F12 消歧（LSP>依赖头>工程符号）+ navigateBack/Forward；`ui_xref_interaction` 4 cases | ✅ PASS |
| `RAC-47` | `XREF-R7-03`/`BR-50` | WorkspaceSymbolIndex 重写：变量/字段/形参/枚举/#define/typedef/.h 原型进索引，行列零漂移、注释/串零伪引用、Lua `M:fn`/`self.x`；11 cases/1556 断言 | ✅ PASS |
| `RAC-48` | `XREF-R7-04/05`、`UI-R7-01`/`BR-52` | ContextDependencyResolver `scanForDocument` + preferredFiles 注入 LSP/索引；LSP 探测 Python/Go/C#/JS/TS/Shell + `resources/lsp/servers.json`；requestSignatureHelp/requestReferences/semanticTokens 接入；状态栏 3 菜单 LeftClick | ✅ PASS |
| `RAC-49` | `UI-R7-02/03`/`BR-53/54` | `WM_SYSKEYDOWN` 仅 Alt+F4/Alt+Space/Alt+Tab 透传（Alt+Up/Down/Z/F10 恢复业务）；设置页仅左键/越界释放、字体表无比例字体、筛选复位/紧凑、主题卡无上限、透明通道 alpha 钳位（恶意全透明皮肤自动复亮） | ✅ PASS |
| `RAC-50` | `DOC-R7-01/02`/`BR-55/56` | 三配置 9/9 CTest 100% PASS（ASan 零告警）；截图矩阵内建像素色彩断言；`v1.2.0` 双产物独立哈希/PE 全 PASS/VERSIONINFO 1.2.0.0；`dist/` 零污垢、SBOM 审计 | ✅ PASS |

## 2 首期交付验收矩阵复核（`AC-01` ~ `AC-16`）

| 编号 | v1.0.0 结论 | v1.0.1 复核 |
|---|---|---|
| `AC-01` | 部分通过（工作集超限） | **通过**：启动 67–71ms（<150）；工作集（空闲修剪后）16–17MB（<30）；100MB 加载 53–56ms（<300）；编码/EOL 无损 |
| `AC-02` | 通过（需防回归） | **通过**：会话恢复单测 + “关闭其他标签”不再强弃，逐一确认 |
| `AC-03` | 部分通过（缺 Batch） | **通过**：Batch 语法接入；10k 行首帧高亮 1.7–4.4ms、增量为 0.19–0.42ms |
| `AC-04` | 部分通过（UI 阻塞） | **通过**：面包屑盘符/图标/坐标修复；查询 0.0001–0.0003ms |
| `AC-05` | 通过 | **通过**（无回归，QuickFix 预览为显式确认） |
| `AC-06` | 部分通过（信任策略瑕疵） | **通过**：L1/L2 收紧 + 官方根注册 + ACE 动态解析 + vswhere 验签 |
| `AC-07` | 通过（并发/Unicode 隐忧） | **通过**：句柄白名单 + Job 强校验 + 全链路 UTF-8（src 全量 0 残留） |
| `AC-08` | 不通过（P0 UI 缺陷） | **通过**（截图 + 强制 150%/200% + IME 坐标 0 偏移；真机多屏建议人工走查） |
| `AC-09` | 部分通过（`-isystem` 截断） | **通过**：`-isystem` 四形式解析 + 项目根/环路防护回归 |
| `AC-10` | 部分通过（LSP 高危） | **通过**：LuaLS 插件屏蔽 + L2 发现放开；官方 `lua-language-server 3.19.2` 真实联调（Ready 181–237ms、诊断 3–8 条、补全 55–74 项、shutdown 5–8ms、cleanup 3–4ms、残留 0） |
| `AC-11` | 通过 | **通过**（`/MP`/skip-rebuild 0–8.5ms 回归） |
| `AC-12` | 部分通过（ReDoS） | **通过**：PCRE2 预算熔断；百万行正则 80–103ms |
| `AC-13` | 脚本级 | **通过**：SV-11/12 自动化 + 打包 PE 审计 |
| `AC-14` | 部分通过（L1 投毒） | **通过**：伪造环境变量/Junction/未签名 vswhere 全 L3 |
| `AC-15` | 部分通过（缺 Fuzz） | **通过**：ASan Fuzz 141,171 轮 0 报告 |

## 3 安全对抗矩阵（`SV-01` ~ `SV-14`）

| 编号 | 自动化/证据 | 结果 |
|---|---|---|
| `SV-01` | 依赖 SBOM（12 组件，MIT/BSD/BSL/Apache 宽松协议，SHA256 锁定）+ 原创图标 | ✅ PASS |
| `SV-02` | `tests/security/sv_02_fake_compiler.cpp`（8 伪造可执行） | ✅ 全 L3 拒绝 |
| `SV-03` | `tests/security/sv_03_dll_hijack.cpp`（真实编译诱饵 DLL + 正对照） | ✅ marker=0 |
| `SV-04` | `quoteWindowsArgument`/`CommandLineToArgvW` 往返 17 组（含 `test & calc.exe`、`%TEMP%`） | ✅ PASS |
| `SV-05` | `tests/security/sv_05_untrusted_workspace.cpp` | ✅ PASS |
| `SV-06` | `intel_sniffer`（≤5 层/桌面止步） | ✅ PASS |
| `SV-07` | `tests/security/sv_07_cycle_blacklist.cpp` + CycleGuard | ✅ PASS |
| `SV-08` | 100MB/1MB 单行/超深嵌套降级（core/intel 用例） | ✅ PASS |
| `SV-09` | ASan fuzz 141,171 轮（畸形 UTF-8/16、括号炸弹、非法正则） | ✅ 0 报告 |
| `SV-10` | 单 Undo 还原 + 写盘中断原文件零变化 + DACL 保护 | ✅ PASS |
| `SV-11` | `tests/security/sv_11_sv12_audit.cpp` | ✅ diff=0 |
| `SV-12` | 自身 PE 导入表 0 网络 DLL | ✅ PASS |
| `SV-13` | `tests/unit/sec_logger.cpp` 脱敏 | ✅ PASS |
| `SV-14` | 停止构建 13–16ms 清树 + `dist/PE-HARDENING-REPORT-*.txt` | ✅ PASS |

## 4 性能基准（v1.1.2 Release 实测）

| 指标 | 门槛 | 实测 | 结论 |
|---|---|---|---|
| GUI 冷启动首帧（默认 hwnd） | < 150 ms | **78.7 / 89.7 / 83.6 ms** | ✅ |
| 空载单标签工作集（空闲修剪后） | < 30 MB | **18.4–18.7 MB** | ✅ |
| 空载私有内存（默认 hwnd） | — | 31.5 / 34.0 / 34.5 MB | 参考 |
| 真 Mica（opt-in composition） | — | 启动 214–244 ms / WS 6.0–6.6 MB / 私有 57.7–59.2 MB | 记录取舍 |
| 100 MB 文件加载（含行索引） | < 300 ms | 53–56 ms | ✅ |
| 10k 行首帧高亮（analyze） | < 40 ms | 1.7–4.4 ms（TsEngine 解析 best ≈32 ms） | ✅ |
| 单键增量重着色 | < 3 ms | 0.19–0.42 ms | ✅ |
| 面包屑查询 | < 5 ms | 0.0001–0.0003 ms | ✅ |
| 本地补全 | < 30 ms | 0.74–4.03 ms | ✅ |
| 百万行正则查找 | < 150 ms | 80–103 ms | ✅ |
| 工具链全量嗅探 | < 1.5 s | 221 ms | ✅ |
| 工具链缓存加载 | < 10 ms | 0.9–1.0 ms | ✅ |
| MSVC 直注 vs vcvars | ≥ 1.5 s | 环境拉起省 1554–2410 ms；端到端省 1153–1778 ms | ✅ |
| 停止构建进程树清理 | < 500 ms | 13–16 ms | ✅ |
| 单实例退出 | < 50 ms | 0.36–0.78 ms | ✅ |

## 5 自动化测试规模（v1.1.2 最终回归）

| 测试目标 | 用例数 | 断言数 | Debug | Release | ASan |
|---|---:|---:|---|---|---|
| `npide_test_core` | 105 | 967,335 | ✅ | ✅ | ✅ |
| `npide_test_security` | 46 | 673 | ✅ | ✅ | ✅ |
| `npide_test_editor` | 40 | 568 | ✅ | ✅ | ✅ |
| `npide_test_intel` | 99 | 2,611 | ✅ | ✅ | ✅（11 SKIP：mock LSP 未构建/本机无 LuaLS） |
| `npide_test_toolchain` | 47 | 686 | ✅ | ✅ | ✅ |
| `npide_fuzz_smoke` | 6 | 727,934 | ✅ | ✅ | ✅（141,171 轮 0 报告） |
| `npide_bench` | 9 | 78 | ✅ | ✅ | ✅（ASan 6× 计时容许） |
| `npide_test_ui` | 57 | 1,719 | ✅ | ✅ | ✅ |
| `npide_mock_lsp_server` | self-test | — | ✅ | ✅ | ✅ |

> 合计约 **409 个测试用例、约 170 万条断言**（`npide_test_ui` 含主题/8 语言词法/状态栏弹窗/设置页无障碍与 DPI 回归；`npide_test_intel` 新增 C#/Rust/Py/TS/YAML/TOML 词法与唯一语言识别用例）。

> 三配置 CTest 均 `100% tests passed, 0 failed`；`/W4` 零警告（自有代码）。

## 6 发布产物与 PE 加固（`dist/`）

| 产物 | 内容 | 证据 |
|---|---|---|
| `NotePad-LiteIDE-1.2.0-standalone/` + `.zip` | 单 `.exe`（`/MT`）+ README + SBOM，无外部 `themes/` | `PE-HARDENING-REPORT-standalone.txt` |
| `NotePad-LiteIDE-1.2.0-portable/` + `.zip` | `.exe` + `portable.flag` + `themes/` + README + SBOM | `PE-HARDENING-REPORT-portable.txt` |
| `SHA256SUMS.txt` / `PACKAGING-SUMMARY.txt` | 双产物独立哈希：standalone `e1b842364572214e…`、portable `702226e53ca4eae5…` | `docs/evidence/PACKAGING-SUMMARY.txt` |

PE 审计：ASLR、DEP、CFG、High-Entropy VA、Security Cookie（/GS）、Guard CF 函数表全部 PASS；导入表无
VC++ 运行时（静态 CRT），非系统依赖列表为空；VERSIONINFO = 1.2.0.0（FILEVERSION 与字符串版均已更新）；Authenticode 未签名（`RSK-09`）。

## 7 已知偏差与后续项

1. **真 Mica 默认关闭**：DirectComposition 路径启动 214–244 ms / 私有内存 ~58 MB，与 `NFR-01`（P0）冲突，
   故默认 HWND 渲染、Mica 以 `NPIDE_RENDERER=composition` 显式启用。取舍理由与两组数据见 §4。
2. **多屏 HiDPI**：本机单屏 125%；100/125/150/200% 通过 `NPIDE_DEBUG_DPI` 强制渲染逐项截图核验，
   真实多显示器跨屏拖动与最小化修剪建议宿主人工走查一次。
3. **交互 E2E**：标签拖拽拆窗、“关闭其他标签页”确认流、右键/面包屑弹窗坐标等已代码级 + 启动级验证，
   建议按 `RAC-06`~`RAC-08` 做一次人工 GUI 走查。
4. **首帧 40 ms 门禁**：对宿主机并行编译负载敏感（quiet 环境 best 32.24 ms / CPU 31.25 ms）；最终门禁建议安静环境执行。
5. **LSP 真实联调**：官方 LuaLS 3.19.2（MIT）为测试期依赖，不随产品分发；`clangd` 本机未安装，C/C++ 语义路径由 mock + 本地 Tree-sitter 覆盖。
6. **v1.1（P2）**：多光标、Minimap、i18n 未实现（范围外）。
