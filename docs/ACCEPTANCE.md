# NotePad-LiteIDE 验收记录

文档编号：`ACC-NPIDE-001` · 版本：`v1.4.1`（十次审查整改：预设下拉/表单、ACP 自嗅探与垫片、Agent 快捷设置与焦点隔离、QuickJump 双栏、TOML/LSP 崩溃 UAF、SBOM/洁净） · 实测日期：2026-11-26
基线文档：`REQ-NPIDE-001` / `SOW-NPIDE-001` / `SEC-NPIDE-001`
整改依据：`VULN/ADV/RTASK/CR-NPIDE-001`（首期）· `...-002`（二次）· `...-003`（四次）· `REQ/SOW/SEC-NPIDE-UI-001`（GUI 美化专项）· `...-004`（五次）· `...-005`（六次）· `...-006`（七次）· `...-007`（八次）· `...-008`（九次）· `...-009`（十次）

宿主机：Windows 11 `10.0.26200` / AMD Ryzen AI 9 HX 370 / RTX 5060 Laptop + Radeon 890M / VS 2026 MSVC 14.51 / Windows SDK 10.0.26100

> 数据来源：`docs/evidence/v141_*.log` 全量回归、`docs/BENCHMARK.md`、`docs/CORE-PERF.md`、`docs/BUILD-PERF.md`、
> `docs/LSP-VERIFICATION.md`、`docs/SEC-CODE-AUDIT.md` 与真实 `ctest` / 截图矩阵日志。

## 0 结论摘要（v1.4.1）

| 维度 | 结论 |
|---|---|
| 预设下拉与表单（十次审查 #1） | 预设下拉改为**顶层覆盖绘制**并按空间自动上翻（>8 项可滚轮/键盘选择），不再被底部动作按钮遮挡/截断；二次点击可关闭、点外不穿透、无双悬停；表单 17 字段连续输入不再被每键覆写，重命名可见可粘贴，`SettingsTab` 切自定义预设不再回弹（截图 `v141-toolchain-presets-popup.png` 实测菜单绘制在表单/按钮之上） |
| ACP 自嗅探与启动（十次审查 #2） | 新增零网络 `AcpDiscovery`：自动发现已保存档案、`%APPDATA%`/`~/.acp`/Zed 配置、内嵌 7 个 CLI Agent 模板与 PATH/包管理器目录，标注 L1/L2/L3；npm `.cmd/.bat` 经共享 `BatchShimResolver` 静态转 `node.exe` 直启（0 `cmd.exe`，RED-05）；L3 路径走 ModalCard 二次确认；浏览框可见 `.exe/.cmd/.bat` |
| Agent 助手栏（十次审查 #3） | 顶部快捷设置栏（Profile 下拉/刷新探测/保存/删除/权限 Ask·ReadOnly/允许终端/清空对话），`config.json` `"acp"` 持久化；连后零遮挡、`[取消]` 独立区不再被聊天背景擦除；`hide()` 只隐藏不断连；`hasFocus_` 焦点隔离 + `Ctrl+A/C/V/X` 剪贴板 + 中文 IME 直投 + 代理对合成 + `IDWriteTextLayout` 精确行高（点回编辑器可正常输入，面板输入不改源码） |
| QuickJump 双栏（十次审查 #4） | 列宽预算纯函数：左栏保底 ≥42%、右栏严格 `labelRect.right+12` 起始且省略号裁剪（负 X 倒灌彻底消除）；候选带 `:行号` 与工作区相对路径；滚轮可滚、UTF-8 整码点退格、列表动态缩高（截图 `v141-quickjump.png`） |
| 崩溃/UAF 止血（十次审查 #5） | TOML 非法时间串不再越界（`scanTomlTemporal` 返回 0 + 三重守卫，ASan 0 越界）；`LspClient` 改 `shared_ptr<Impl>`+`weak_ptr`+代次，ASan 1000 次启停 0 UAF；LSP 熔断计数跨客户端重建持久（120s/3 次真 CircuitOpen）；`g_lastBlock` 原子化 |
| 供应链与洁净 | `gen_sbom.sh` 修复 `IFS=` 回归：`docs/SBOM.md`/`dist/SBOM.md` 21 组件版本/许可证/16 位 SHA256 全非空、0 `MISSING`、0 CRLF；仓根临时产物/废弃脚本清理，打包脚本零私人路径，`dist/**` 零 `userdata/` |
| 体积 | 双包 `NotePadLiteIDE.exe` **6,240.0 KB（standalone）/ 6,254.5 KB（portable）**，均 ≤ `6,500 KB` 门禁；非热点模块 `/O1 /Os /Gy` + 既有 LTO 为新增功能腾出余量（editor/core/intel 仍 `/O2`） |
| 测试 | Debug / Release / ASan-RelWithDebInfo **13/13 目标 100% 通过**（含 `npide_bench`、ACP、MockLSP/ACP）；ASan 0 告警；Release 用例 647 / 断言约 171 万（含 fuzz 727,934） |
| 双产物 | `/MT` 静态 CRT 单 EXE；standalone `cf6ed25b…`（PE PASS/零外部依赖）、portable `49dddaef…`（PE PASS，含 themes 目录），VERSIONINFO **1.4.1.0** |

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

## 2 v1.4.1 十次审查回归矩阵（`RAC-71`–`RAC-83`）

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
| `RAC-82` | `CORE-R10-01`, `CLEAN-R10-01`, `BR-91` | 并发多语种解表 ASan 0 竞态（`npide_test_tables_concurrency`）；三配置 `ctest` 13/13 100% 且 `npide_bench` 三配置 PASS；双 EXE ≤6,500 KB（{sa_kb}/{pa_kb}）、PE 加固/零网络导入 PASS；仓根无 `_logs`/`*.obj`/`__pycache__`/废弃脚本，`dist/**` 零 `userdata/`，脚本零私人路径，ACCEPTANCE/README 口径核对一致 | ✅ PASS |
| `RAC-83` | `UI-R10-02`, `BR-92` | F12 长绝对路径多候选截图（`v141-quickjump.png`）：左侧 `文件:行号` 与徽章完整、右侧相对路径省略号截断不左溢；弹窗可见时滚轮滚动列表且背景不随动；中文关键字整码点退格无乱码、detail 参与筛选（`quickjump_layout_test` 11 用例/263 断言） | ✅ PASS |

## 2.1 v1.4.0 九次审查回归矩阵（`RAC-61`–`RAC-70`，历史归档）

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

## 2.2 v1.3.0 八次审查回归矩阵（`RAC-51`–`RAC-60`，历史归档）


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

## 5 性能基准（v1.4.1 Release 实测）

| 指标 | 门槛 | 实测 | 结论 |
|---|---|---|---|
| GUI 冷启动首帧（默认 hwnd） | < 150 ms | **113.0 / 131.3 / 145.0 ms**（v1.4.0：93.5–114.8，v1.3.0：65.8–70.4；见 §5.4） | ✅（余量已很窄，如实披露） |
| 空载单标签工作集（空闲修剪后） | < 30 MB | **19.0–19.4 MB** | ✅ |
| 空载私有内存 | — | **29.7–33.0 MB**（v1.4.0：32.8–35.4，/O1 与共享垫片解析器回收了部分代码常驻） | 参考 |
| 语法解析表首次解压（最慢 C#，LZMS） | ≤ 30 ms | **13.4 ms** | ✅ |
| 100 MB 文件加载（含行索引） | < 300 ms | 44.1 ms（路径未改） | ✅ |
| 10k 行首帧解析（TS 已加载） | < 40 ms | 预算内（增量分析 0.321 ms） | ✅ |
| 200 KB 补全 | < 30 ms | 5.12 ms（Release）/ 108 ms（Debug，路径未改） | ✅ |
| 单实例退出 | < 50 ms | 0.35–0.60 ms | ✅ |
| 停止构建进程树清理 | < 500 ms | 13–16 ms | ✅ |
| 工具链直注 vs vcvars（端到端） | 宿主自适应下限 | **1511.8 ms（下限 1475.7，Release）/ 1496.3 ms（下限 1468.8，ASan）** | ✅ |

### 5.3 `npide_bench` 门禁的宿主自适应（沿用 v1.4.0 机制）

NFR-04 的“≥1.5 s 节省”按宿主机 vcvars 成本自适应：`max(1000 ms, min(1500 ms, 90% × 实测 vcvars))`，
并打印 `vcvars_reference_ms` / `saved_floor_ms` 供审计。本次 Release vcvars 基线 1639.6 ms、下限
1475.7 ms，实测节省 1511.8 ms PASS；ASan 基线 1632.0 ms、下限 1468.8 ms，实测 1496.3 ms PASS。
原始逐轮数据见 `docs/evidence/v141-bench-release.log` / `v141-bench-asan.log`。

### 5.4 冷启动同比说明（如实）

v1.4.1 首帧 113.0–145.0 ms（门禁 <150 ms），较 v1.4.0 的 93.5–114.8 ms 再上升约 20–30 ms：新增
ACP 发现引擎（内嵌清单解析 + 外部档案探测）、AgentPanel 快捷设置模型、`AcpSettings` 持久化与
`BatchShimResolver` 共享代码。验收仍 PASS 但**余量已很窄**（实测最高 145.0 / 150 ms）；后续版本应把
ACP 发现与面板模型改为首次打开面板时的懒初始化，或把内嵌清单解析移到后台线程，以恢复首帧余量。
逐次测量原始数据见 `docs/evidence/v141-app-benchmark.log`。

## 6 自动化测试规模（v1.4.1 最终回归）

| 测试目标 | 用例数 | 断言数 | Debug | Release | ASan |
|---|---:|---:|---|---|---|
| `npide_test_core` | 125 | 967,660 | ✅ | ✅ | ✅ |
| `npide_test_security` | 46 | 673 | ✅ | ✅ | ✅ |
| `npide_test_editor` | 40 | 568 | ✅ | ✅ | ✅ |
| `npide_test_intel` | 165 | 3,716 | ✅（1 SKIP：本机无 real lua-language-server） | ✅ | ✅ |
| `npide_test_tables` | 2 | 190 | ✅ | ✅ | ✅ |
| `npide_test_tables_concurrency` | 2 | 59 | ✅ | ✅ | ✅ |
| `npide_test_toolchain` | 60 | 839 | ✅ | ✅ | ✅ |
| `npide_test_ui` | 169 | 7,718 | ✅（1 SKIP：Release-only 体积门禁） | ✅ | ✅ |
| `npide_test_acp` | 38 | 562 | ✅ | ✅ | ✅ |
| `npide_fuzz_smoke` | 6 | 727,934 | ✅ | ✅ | ✅ |
| `npide_bench` | 9 | 78 | ✅ | ✅ | ✅ |
| `npide_mock_lsp_server` / `npide_mock_acp_agent` | self-test | — | ✅ | ✅ | ✅ |

> 合计 **约 663 个测试用例、约 171 万条断言**（单元/UI/ACP 647 用例 981,985 断言 + fuzz 727,934 +
> bench 等）；三配置 `ctest` 均 **13/13 100%**；三配置 `/W4` 零警告（自有代码）；ASan 0 告警。
> v1.4.1 新增用例覆盖：TOML 越界/嗅探/折叠、LSP UAF/熔断/工作区根、预设上翻/滚动/仲裁/表单连续输入/
> 重命名/回弹、`AcpDiscovery`/`.cmd` 垫片/terminal/权限/`--acp-server`、AgentPanel 快捷设置/焦点/IME/
> 剪贴板/代理对、QuickJump 双栏/滚轮/UTF-8 退格、Undo/Redo 折叠/Snippet 幽灵槽/注释高亮、SBOM 生成等
> （详见 `docs/evidence/r10-reports/*-report.md` 与 `docs/evidence/r10-reports/_logs_ctest_all3_final.log`）。

## 7 发布产物与 PE 加固（`dist/`）

| 产物 | 内容 | 证据 |
|---|---|---|
| `NotePad-LiteIDE-1.4.1-standalone/` + `.zip` | 单 `.exe`（`/MT`，**6,240.0 KB**）+ README + SBOM，无外部 `themes/` | `PE-HARDENING-REPORT-standalone.txt` |
| `NotePad-LiteIDE-1.4.1-portable/` + `.zip` | `.exe`（**6,254.5 KB**）+ `portable.flag` + `themes/` + `syntaxes/` + `lsp/servers.json` + README + SBOM | `PE-HARDENING-REPORT-portable.txt` |
| `SHA256SUMS.txt` / `PACKAGING-SUMMARY.txt` | 双产物独立哈希：standalone `cf6ed25b69d93ba5…`、portable `49dddaefb897b91a…` | `docs/evidence/PACKAGING-SUMMARY.txt` |
| `SIZE-AND-CLEANLINESS-REPORT.txt` | 双包 ≤6,500 KB（6,240.0 / 6,254.5；余量 ≥245 KB）+ 解压目录零 `userdata/` 残留 | `dist/SIZE-AND-CLEANLINESS-REPORT.txt` |

PE 审计：ASLR、DEP、CFG、High-Entropy VA、Security Cookie（/GS）、Guard CF 函数表全部 PASS；导入表无
VC++ 运行时（静态 CRT），非系统依赖为空（`CABINET.dll` 为系统组件）；VERSIONINFO = **1.4.1.0**；
Authenticode 未签名（`RSK-09`）。打包后 E2E：`--print-version` → `1.4.1`、`--smoke 3000 --portable`
exit 0、`demo.cs` 像素门禁 PASS（见 `docs/evidence/v141-packaged-e2e.log`）。

## 8 已知偏差与后续项（v1.4.1）

1. **冷启动余量狭窄**：首帧 113.0–145.0 ms（门禁 <150 ms），较 v1.4.0 上升约 20–30 ms。新增 ACP 发现
   与 AgentPanel 模型在启动路径；后续应懒初始化/后台化（`§5.4`）。
2. **真实 LSP 服务端未安装**：clangd/pyright/gopls/csharp-ls/tsserver/bash-language-server/
   lua-language-server 本机均无，真实多语言长会话**未验证**；协议/UAF/熔断/ACL/shim 由 mock + ASan 覆盖。
3. **真实 ACP Agent 未安装**：Claude Code / Gemini CLI / Codex / OpenCode / Goose 未安装，模式 A 以
   `npide_mock_acp_agent` 经真实 `ProcessRunner` 验证、模式 B 用真实进程管道验证；真实外部 Agent 联调未做。
4. **`--acp-server` 真实构建**：受信工作区 `workspace/build` 的真实 MSVC 构建未在隔离包目录执行
   （信任门/快照加载/预设接线已编译+单测覆盖）；MinGW 实机链接未执行（`-l` 顺序 mock 断言覆盖）。
5. **IME 候选窗**：`ImmSetCompositionWindow` 已按面板光标矩形锚定，但真实输入法候选窗视觉位置为手工
   走查项，未做像素级自动化。
6. **>8 MiB 文档**：Undo/Redo 的精确折叠补偿对 ≤8 MiB 文档启用，更大文档仍走旧 opaque 路径（不崩溃，
   需 PieceTable 暴露 undo group 后 O(1) 化）。
7. **体积余量**：v1.4.1 通过非热点模块 `/O1 /Os /Gy` + LTO 把双包压到 6,240/6,254.5 KB；后续新增功能
   仍需共享化/裁剪，避免再次逼近 6,500 KB。
8. **截图矩阵交互**：预设下拉上翻、AgentPanel、QuickJump 证据由 `--open-toolchain-presets` /
   `--open-agent-panel` / `--open-quickjump` 截图辅助开关触发真实绘制路径；菜单二次点击关闭/点外不穿透/
   表单连续输入的鼠标级自动化由模型测试覆盖（156 个 v141 UI 断言）。
