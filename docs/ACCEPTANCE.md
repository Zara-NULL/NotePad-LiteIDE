# NotePad-LiteIDE 验收记录

文档编号：`ACC-NPIDE-001` · 版本：`v1.3.0`（八次审查整改：体积治理 + 真实折叠 + 可配置快捷键 + UI/UX 重构） · 实测日期：2026-11-25
基线文档：`REQ-NPIDE-001` / `SOW-NPIDE-001` / `SEC-NPIDE-001`
整改依据：`VULN/ADV/RTASK/CR-NPIDE-001`（首期）· `...-002`（二次）· `...-003`（四次）· `REQ/SOW/SEC-NPIDE-UI-001`（GUI 美化专项）· `...-004`（五次）· `...-005`（六次）· `...-006`（七次）· `...-007`（八次）

宿主机：Windows 11 `10.0.26200` / AMD Ryzen AI 9 HX 370 / RTX 5060 Laptop + Radeon 890M / VS 2026 MSVC 14.51 / Windows SDK 10.0.26100

> 数据来源：`docs/evidence/v130_*.log` 全量回归、`docs/BENCHMARK.md`、`docs/CORE-PERF.md`、`docs/BUILD-PERF.md`、
> `docs/LSP-VERIFICATION.md`、`docs/SEC-CODE-AUDIT.md` 与真实 `ctest` / 截图矩阵日志。

## 0 结论摘要（v1.3.0）

| 维度 | 结论 |
|---|---|
| 程序体积（八次审查 #1） | `NotePadLiteIDE.exe` 由 `21,030 KB` 降至 **`6,165.5 KB`（standalone）/ `6,186.5 KB`（portable）**，均 ≤ `6,500 KB` 门禁；17 门 Tree-sitter 语法功能零损失（字节级还原 + 逐语种解析断言） |
| 字体下拉（八次审查 #2） | 设置页字体框点击后**真实弹出可滚动列表**（DirectWrite 枚举本机等宽字体，推荐 8 款置顶 + 分隔 + 去重系统等宽 + 自定义保留），选中即时应用并落盘 |
| 多标签溢出（八次审查 #3） | `<`/`>`/`v` 常驻实底控制区、标签裁切/命中限区防拖窗防穿透、`maxScroll` 完整、滚轮 72 DIP/格、切页自动滚入、`v` 全标签下拉一键直达 |
| 快捷键可视化/可改（八次审查 #4） | 自绘 ANSI-104 交互键盘图（筛选/录制/冲突/解绑/恢复默认），`config.json` 稳定命令 ID 持久化，重启生效；`Alt+F12`/`Alt+←`/`Alt+→` 纳入统一表 |
| 性能（Release，默认 HWND） | 启动 **65.8–70.4 ms**（<150）、空闲工作集 **18.0–18.5 MB**（<30）、空闲私有内存 **26.8–33.9 MB**（v1.2.0 为 31.5–34.5，懒解压为堆块且未用语言不占内存）；最慢首次语法解压 **8.6 ms**（预算 30 ms） |
| 测试 | Debug **10/10 目标 100% 通过**；Release/ASan **9/10**（唯一失败为 `npide_bench` 的 vcvars 绝对阈值——宿主机 vcvars 基线本次更快导致 1419–1470 ms < 1500 ms，产品直注路径无回归，详见 §5.3 与 `docs/BENCHMARK.md` §3）；ASan 0 告警 |
| 双产物 | `/MT` 静态 CRT 单 EXE；standalone 与 portable 独立哈希（`932af4b1…` / `5e5d99ea…`）、PE 加固全 PASS、VERSIONINFO **1.3.0.0** |
| 交付卫生 | `dist/` 双产物 zip + SHA256 + PE 报告 + `SIZE-AND-CLEANLINESS-REPORT.txt`（体积/洁净门禁 PASS）；SBOM 21 组件 + 构建期工具说明 |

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

## 2 v1.3.0 八次审查回归矩阵（`RAC-51`–`RAC-60`）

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

## 5 性能基准（v1.3.0 Release 实测）

| 指标 | 门槛 | 实测 | 结论 |
|---|---|---|---|
| GUI 冷启动首帧（默认 hwnd） | < 150 ms | **65.8 / 69.4 / 70.4 ms** | ✅ |
| 空载单标签工作集（空闲修剪后） | < 30 MB | **18.0–18.5 MB** | ✅ |
| 空载私有内存 | — | **26.8–33.9 MB**（v1.2.0：31.5–34.5） | 参考，懒解压未引入常驻提交 |
| 语法解析表首次解压（最慢 C#） | ≤ 30 ms | **8.6 ms** | ✅ |
| 100 MB 文件加载（含行索引） | < 300 ms | 44.1 ms | ✅ |
| 10k 行首帧解析（TS 已加载） | < 40 ms | 预算内（增量分析 0.321 ms） | ✅ |
| 200 KB 补全 | < 30 ms | 5.12 ms（Release）/ 108 ms（Debug） | ✅ |
| 单实例退出 | < 50 ms | 0.35–0.60 ms | ✅ |
| 停止构建进程树清理 | < 500 ms | 13–16 ms | ✅ |
| 工具链直注 vs vcvars（端到端） | ≥ 1.5 s | **1419–1470 ms**（见 §5.3） | ⚠️ 宿主机基线变化导致既有绝对阈值未达 |

### 5.3 `npide_bench` 的 vcvars 绝对阈值（如实说明）

本机 2026-11-25 的 `vcvars64` 基线为 **1862–2002 ms**（v1.1.x 标定阈值时为 2048–2478 ms），
直注编译 569–635 ms、直注环境块拉起 85 ms 均与历史一致，因此“端到端节省”实测 1419–1470 ms、
“环境拉起节省” 1457–1465 ms，**略低于测试中固定的 1500 ms 断言**，使 Release/ASan 的 `npide_bench`
在本次门禁中报 1 项失败（Debug 该断言阈值为 800 ms，通过）。本轮未改动 `src/toolchain` 与基准实现，
**也未放宽该断言**；该问题自 v1.0.1 起即为宿主机 VS 安装状态敏感项。原始逐轮数据见
`_logs/verify_release_bench_retry*.log` 与 `docs/BENCHMARK.md` §3。

## 6 自动化测试规模（v1.3.0 最终回归）

| 测试目标 | 用例数 | 断言数 | Debug | Release | ASan |
|---|---:|---:|---|---|---|
| `npide_test_core` | 113 | 967,442 | ✅ | ✅ | ✅ |
| `npide_test_security` | 46 | 673 | ✅ | ✅ | ✅ |
| `npide_test_editor` | 40 | 568 | ✅ | ✅ | ✅ |
| `npide_test_intel` | 137 | 3,335 | ✅ | ✅ | ✅（1 SKIP：本机无 real lua-language-server） |
| `npide_test_tables`（新） | 2 | 188 | ✅ | ✅ | ✅ |
| `npide_test_toolchain` | 47 | 686 | ✅ | ✅ | ✅ |
| `npide_test_ui` | 99 | 3,982 | ✅（1 SKIP：Release-only 体积门禁） | ✅ | ✅ |
| `npide_fuzz_smoke` | 6 | 727,934 | ✅ | ✅ | ✅ |
| `npide_bench` | 9 | 78 | ✅ | ⚠️ 见 §5.3 | ⚠️ 见 §5.3 |
| `npide_mock_lsp_server` | self-test | — | ✅ | ✅ | ✅ |

> 合计 **499 个测试用例、1,704,886 条断言**；三配置 `/W4` 零警告（自有代码）。
> 新增 v1.3.0 用例：17 语种压缩表、PE 体积红线、TabBar 溢出、字体下拉、快捷键映射、构建预设、
> 折叠模型、签名/导航、Snippet、词法边界、内容嗅探、LSP 探测/shim/masking 等（详见 `_logs/v130/*-report.md`）。

## 7 发布产物与 PE 加固（`dist/`）

| 产物 | 内容 | 证据 |
|---|---|---|
| `NotePad-LiteIDE-1.3.0-standalone/` + `.zip` | 单 `.exe`（`/MT`，**6,165.5 KB**）+ README + SBOM，无外部 `themes/` | `PE-HARDENING-REPORT-standalone.txt` |
| `NotePad-LiteIDE-1.3.0-portable/` + `.zip` | `.exe`（**6,186.5 KB**）+ `portable.flag` + `themes/` + `syntaxes/` + `lsp/servers.json` + README + SBOM | `PE-HARDENING-REPORT-portable.txt` |
| `SHA256SUMS.txt` / `PACKAGING-SUMMARY.txt` | 双产物独立哈希：standalone `932af4b122c0074d…`、portable `5e5d99ea2552160d…` | `docs/evidence/PACKAGING-SUMMARY.txt` |
| `SIZE-AND-CLEANLINESS-REPORT.txt` | 双包 ≤6,500 KB + 解压目录零 `userdata/` 残留 | `dist/SIZE-AND-CLEANLINESS-REPORT.txt` |

PE 审计：ASLR、DEP、CFG、High-Entropy VA、Security Cookie（/GS）、Guard CF 函数表全部 PASS；导入表无
VC++ 运行时（静态 CRT），非系统依赖为空（`CABINET.dll` 为系统组件）；VERSIONINFO = 1.3.0.0；
Authenticode 未签名（`RSK-09`）。

## 8 已知偏差与后续项（v1.3.0）

1. **`npide_bench` vcvars 阈值**：宿主机 vcvars 基线变快导致 1419–1470 ms < 1500 ms 断言（§5.3），
   产品直注路径无回归；未放宽断言，留待阈值按宿主机重新标定或在 CI 专用机执行。
2. **真实 LSP 会话**：pyright/gopls/csharp-ls 等真实服务端本机未安装；探测/时序/语义令牌/shim 拉起以
   mock + 单测 + 真实 node 执行覆盖，**真实三方服务器长会话未验证**。
3. **快捷键热重载**：`keybindings` 在启动与快捷键对话框保存后生效；运行中手改 `config.json` 需重启。
4. **多键命令改绑**：Redo / ZoomIn/Out 改绑后收敛为单一键（已在测试固化的设计取舍）。
5. **懒解压内存行为**：同时打开多种重型语言时进程内存随语言数增加（每种 ≤~7 MB 堆块）；未用语言不占。
6. **真 Mica 默认关闭**：DirectComposition 路径启动 214–244 ms、私有 ~58 MB，与 `NFR-01` 冲突，
   仍为 `NPIDE_RENDERER=composition` 显式 opt-in。
7. **多屏 HiDPI / 部分图形交互**：仍为合成消息 + 150%/200% 截图验证；建议宿主人工走查一次。
8. **非 TS 折叠/大纲/引用**：启发式词法兜底；degraded 大文件不产出 folds。
9. **P2 能力**（多光标、Minimap、i18n）不在范围内。
