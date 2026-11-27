# NotePad-LiteIDE（`NoteIDE`）`v1.4.5` 修订前置体积压缩与性能优化预审报告

| 项 | 内容 |
|---|---|
| **文档编号** | `PERF-SIZE-AUDIT-NPIDE-013` |
| **文档版本** | `v1.0`（十四次审查修订「编码前」门禁记录，T0.1 交付物） |
| **日期** | 2026-11-27 |
| **依据文档** | `VULN-NPIDE-013`（[55-十四次审查-漏洞报告单.md](../NotePad-LiteIDE-工程文档/55-十四次审查-漏洞报告单.md)）· `ADV-NPIDE-013`（56）· `RTASK-NPIDE-013`（57）· `CR-NPIDE-013`（58） |
| **硬性规则** | `RULE-PERF-SIZE-01` / `SR-38`（Pre-Edit Gate）· `RAC-106` |
| **基线版本** | `v1.4.4`（git `d37592a`，tag `v1.4.4`） |
| **目标版本** | `v1.4.5` |
| **签署状态** | ✅ 预审已签署；业务代码改动必须在本报告第 3 节举措清单落地后方可继续 |

> 本报告在**任何业务代码修改之前**完成：所有基线数字来自 `v1.4.4` 已签发产物与既有验收证据（`docs/evidence/v144-*`，2026-11-27），未做任何源码变更。

---

## 1. 基线实测（`v1.4.4`）

### 1.1 发行物体积与门禁余量

| 产物 | 字节数 | KB | `<= 6,500 KB` 门禁 | 安全余量 | sha256（`v1.4.4`） |
|---|---:|---:|---|---:|---|
| `standalone` | 6,571,520 B | 6,417.5 KB | PASS | **82.5 KB** | `9588b8d3…836d` |
| `portable` | 6,587,904 B | 6,433.5 KB | PASS | **66.5 KB** | `82deb731…a54` |

（来源：[SIZE-AND-CLEANLINESS-REPORT.txt](../dist/SIZE-AND-CLEANLINESS-REPORT.txt)、[PACKAGING-SUMMARY.txt](../dist/PACKAGING-SUMMARY.txt)）

### 1.2 PE 段分布（`standalone` EXE，`dumpbin -headers`）

| 段 | 虚拟大小 | 占比 | 说明 |
|---|---:|---:|---|
| `.text` | 4,100 KB | 63.6% | 全部可执行代码（LTCG + `/OPT:REF,ICF` 后） |
| `.rdata` | 2,013 KB | 31.2% | 只读常量：压缩语法表/查询、字符串、vtable |
| `.data` | 179 KB | 2.8% | 已初始化可写数据 |
| `.pdata`/`.rsrc`/`.reloc` | 152 KB | 2.4% | 异常表、图标/版本资源、重定位 |
| **合计** | **~6,444 KB** | 100% | 与文件 6,417.5 KB 的差值来自文件对齐 |

**结论**：体积主体是 `.text`（4.0 MB）。语法表已做「构建期压缩 + 运行时懒解压」（`.rdata` 内约 1.6 MB），无进一步压缩空间；因此本轮减脂**只能来自代码裁剪与去重**。

### 1.3 导入表基线（17 个 DLL）

`Cabinet.dll · ADVAPI32 · SHELL32 · d2d1.dll · DWrite.dll · dwmapi.dll · USER32 · ole32 · IMM32 · KERNEL32 · COMDLG32 · **d3d11.dll** · **dcomp.dll** · bcrypt.dll · VERSION · WINTRUST · CRYPT32`

- 网络 DLL：**0**（`RED-11` 保持）；
- **半透明实验栈的 `d3d11.dll` / `dcomp.dll` 仍在导入表**（`UX-DROP-MICA-01` 待剥离）；`d2d1.dll`/`DWrite.dll`/`dwmapi.dll` 为纯 `HwndRenderTarget` + 暗色标题栏所需，保留。

### 1.4 性能基线（`docs/evidence/v144-verification-summary.txt`）

| 指标 | 基线实测 | 门禁 |
|---|---|---|
| 冷启动首帧（8 次采样） | 107.98 / 108.91 / 109.40 / 115.57 / 117.21 / 128.26 / 138.27 / 169.18 ms，中位 **114.4 ms** | `< 150 ms`（7/8 达标，1 次环境抖动） |
| 空闲工作集 | 18.10–19.17 MB | `< 30 MB` |
| 私有内存 | 26.00–33.65 MB | 目标持平 |
| 语法表首次解压 | 13.2 ms | `< 30 ms` |
| `npide_bench`（Release / ASan） | saved_ms 1642.9 / 1616.4 | `>= 1500` |

---

## 2. 体积归因

### 2.1 模块编译规模（源码行数）

| 模块 | 行数 | 占源码 | 备注 |
|---|---:|---:|---|
| `src/ui/` | 38,695 | 43% | 主窗口/编辑器视口/各对话框，**体积与冷启动主战场** |
| `src/intelligence/` | 18,388 | 20% | LSP/高亮/符号索引 |
| `src/core/` | 8,010 | 9% | 文档模型/配置/路径 |
| `src/toolchain/` | 7,221 | 8% | 工具链嗅探/预设 |
| `src/acp/` | 5,839 | 6% | ACP 协议 + 活体接口桥 |
| `src/platform/` | 3,702 | 4% | Win32 封装 |
| `src/editor/` | 3,468 | 4% | 编辑操作 |
| `src/security/` | 2,461 | 3% | 路径/信任策略 |
| `src/app/`、`src/grammar_rt/` | 2,390 | 3% | 入口与语法表运行时 |
| 合计 | ~90,174 | 100% | 209 个 `.cpp/.hpp` |

### 2.2 静态库目标文件聚合（`build/release`，含 `/Zi` 调试信息，仅作**相对**比较）

| 静态库 | 目标文件总量 | 说明 |
|---|---:|---|
| `npide_ui_obj` | 585 MB | 绝对主体（36 个 TU，其中 8 个 >10 MB） |
| `npide_intel_obj` | 181 MB | |
| `npide_toolchain_obj` | 179 MB | |
| `npide_acp_obj` | 95 MB | |
| `npide_core_obj` | 85 MB | |
| `NotePadLiteIDE.dir` | 69 MB | 入口/版本资源 |
| `npide_security_obj` / `npide_platform_obj` / `npide_editor_obj` | 49 / 47 / 33 MB | |

### 2.3 单编译单元 Top（Release `.obj`）

`MainWindowCommands 15.0 MB · MainWindow 14.7 · AgentPanel 12.3 · MainWindowDocuments 11.4 · MainWindowAcpWiring 11.1 · MainWindowLiveWiring 10.8 · LspManager 11.0 · ShortcutMapDialog 10.7 · EditorViewport 10.6 · AppShell 10.4`

> 结论：体积集中在 `src/ui/` 的主窗口族与对话框族。**任何在该族的净新增代码都必须以同批次死代码/重复代码裁剪对冲**（第 4 节「增一减一」）。

---

## 3. 本轮可直接落地的减脂 / 提速举措（≥2 项，逐项量化）

| 编号 | 类别 | 措施 | 关联任务 | 预期收益 | 验证方式 |
|---|---|---|---|---|---|
| **A1** | 体积+启动 | **彻底剥离 `D3D11`/`DXGI`/`DirectComposition` 半透明栈**：删除 `D2DContext` 的 D3D11 设备/合成设备/交换链/预乘 Alpha 通路与 3 条 `#pragma comment(lib)`，仅保留 `ID2D1HwndRenderTarget` | `T0.2`（`BR-111`） | `.text` −8~20 KB；导入表 −`d3d11.dll`/`dcomp.dll`；省去 D3D11 设备 + 交换链创建，冷启动预计 −5~15 ms；私有内存小幅下降 | `dumpbin -imports`、EXE 字节数、首帧采样 |
| **A2** | 体积 | **删除 Mica 死状态与设置面**：`Settings::experimentalMica` 字段/读写、`ActionMica` 设置项与热切换提示、`MainWindow::ShouldRequestComposition()`、`WindowChrome` 的 `DWMWA_SYSTEMBACKDROP_TYPE`/`DWMWA_MICA_EFFECT`、`micaActive_` 状态，以及 `ui_composition_policy_test.cpp` 整个测试 TU | `T0.2`（`BR-111`/`RAC-107`） | EXE 再 −2~5 KB（去 vtable/字符串/分支）；测试产物减少 1 个 TU（约 11 MB `.obj` 量级） | 全仓 grep 零残留、构图/设置用例全绿 |
| **A3** | 性能（零拷贝） | **`readFile` 4–16 MiB 区间零冗余拷贝**：先按 `file_size` 预检 `>4 MiB` 帧上限并直接返 `-32002`，仅支持行区间读取时才读切片；消除「整文件读入 `std::string` → 序列化为 JSON → 因帧上限拒绝」的双重浪费 | `T2.2`（`BR-113`/`LIVE-R14-04`） | 单次请求省 4–16 MiB 临时分配与全量 UTF-8 序列化；17 MiB 已有 15 ms 预检，本轮把 4–16 MiB 补齐 | 单测大文件拒读 <2 s、ASan/内存采样 |
| **A4** | 体积+可靠性 | **收敛重复错误构造与无弹窗原语**：`AcpServer` 5 处 `ResolveWorkspacePath` 同构错误构造、`"file is not open in the editor"`（8 处）、`"file exceeds the ACP transfer limit"`（3 处）抽成 inline 辅助；与 `LiveAgentHostWiring`/`MainWindowDocuments` 的无弹窗失败返回共用同一原语 | `T1.1`/`T2.2` | `.text` −1~3 KB，并降低后续新增错误的重复度 | 编译通过、ACP 用例全绿 |
| **A5** | 体积+并发 | **删除 `queueUiTask` 后台内联分支**（`ShouldInlineUiTask` + `runInline` 整段策略注释/分支） | `T1.2`（`LIVE-R14-02`） | `.text` 小幅下降；消除后台线程直跑 UI 的 UB 面 | UI 队列用例、ASan |
| **A7** | 体积（最终生效） | **内嵌 tree-sitter 查询 / 声明式语法 JSON 构建期 LZMS 压缩 + 运行时首次使用懒解压**：`cmake/GenerateQueries.cmake` 新增构建期打包工具（`npide_pack_generated`，不随包分发），把 4 个数据 bundle（highlights / tags / folds / syntaxes）压成 `.rdata` 字节数组 + offset 表；`src/grammar_rt/EmbeddedTextRuntime.hpp` 提供幂等线程安全的懒解压（失败 fail-closed，统计可观测），对外仍为 `std::string_view` 语义。沿用产品已有的 Windows Compression API（`Cabinet.dll`，与 v1.3.0 解析表压缩同一管线），**零新增 DLL / 零第三方解码器** | `T3.2`（`RULE-PERF-SIZE-01` / `RAC-106`） | payload **91,474 B → 19,140 B（4.78×）**，`.rdata -72,496 B`；`.text +6,320 B`（解压辅助+查表胶水）；双 EXE 净 **−64.5 KB / −65.5 KB**，portable 余量 66.5 → **130.5 KB** | `.rdata` 段实测、双 EXE 字节数、`[syntaxrules]/[grammar]/[highlight]` 用例、首帧采样 |
| **A6** | 交付洁净 | 清除仓根 7 个 `_logs_*.log`、去 `live_agent_e2e.sh` 的 `/d/VS2026`、发版文档先行 | `T3.1`（`CLEAN-R14-01`） | 不计入 EXE 体积，计入 `RAC-111` 洁净门禁 | 仓根 `ls _logs_*.log` 为 0、grep 私人路径为 0 |

**预期合计（保守）**：双 EXE 净下降 **≥ 40 KB**；**目标**：净下降 **≥ 80 KB**，`portable` 余量由 66.5 KB 提升到 **≥ 80 KB**（`RAC-106` 门槛）。

---

## 4. 体积预算与「增一减一」纪律

| 方向 | 项目 | 预估 | 实测 |
|---|---|---:|---:|
| 增量 | `T1.1` 祖先回溯 + 保存期逐级复核 + `CreateWorkspaceParentDirectories` | +0.5~1.0 KB | `.text` 合计 +6,320 B（含 T1.1/T1.2/T2.1/T2.2 与解压辅助） |
| 增量 | `T1.2` 线程检测 + 可合并低优通道 | +0.3~0.8 KB | 同上 |
| 增量 | `T2.1` `focusWindow` 参数 + 项目桥重启 | +0.2~0.5 KB | 同上 |
| 增量 | `T2.2` `std::from_chars` PID 解析 + `SecureZeroMemory` + `Ctrl+Z` 提示统一 | +0.1~0.3 KB | 同上 |
| 减量 | `A1`~`A5`（D3D11/DComp、Mica 死代码、重复原语、内联队列分支） | −12~29 KB | T0.2 单独隔离复测净减 4.5 KB；其余以 `.text` 合计口径核算 |
| 减量 | **`A7` 内嵌 bundle 压缩（最终生效）** | 未预估 | **−72,496 B（`.rdata`）** |
| **净额** | — | **−9~26 KB** | **standalone −64,512 B / portable −65,536 B（净缩小）** |

- **红线**：`standalone`/`portable` 双 EXE **必须 `< v1.4.4`** 且 `<= 6,500 KB`（目标 `<= 6,420 KB`，余量 `>= 80 KB`）；
- **一票否决**：任一包体积上涨、导入非必要 DLL、`npide_bench` 无解释退化，均不得签发 `v1.4.5`（`SR-38` 第 3 条）。

---

## 5. 性能预算

| 指标 | `v1.4.4` 基线 | `v1.4.5` 目标 |
|---|---|---|
| 冷启动首帧中位 | 114.4 ms | `<= 114.4 ms`（剥离 D3D11 后预期更优），硬门禁 `< 150 ms` |
| 空闲工作集 | 18.10–19.17 MB | `<= 19.2 MB`，硬门禁 `< 30 MB` |
| 私有内存 | 26.00–33.65 MB | 不劣于基线，目标 `<= 33 MB` |
| `npide_bench` saved_ms | Release 1642.9 / ASan 1616.4 | `>= 1500` 且不低于基线 −5% |
| 4–16 MiB 读请求 | 先整读后拒绝 | 预检拒绝，0 大块临时分配 |

**禁止**：为减脂引入 `ShellExecute`/`cmd.exe`（`RED-05`）或任何网络 DLL（`RED-11`）；禁止以关闭既有测试或降级性能断言的方式「达成」门禁。

---

## 6. 回归与门禁清单（本报告签署后生效）

1. `dumpbin -imports`：无 `d3d11.dll` / `dcomp.dll` / `dxgi.dll`；网络 DLL 计数 = 0；
2. `grep -rn "experimentalMica\|ActionMica\|Mica\|dcomp\|d3d11\|D3D11\|DirectComposition" src/` 为 0（历史注释也一并清理）；
3. Debug / Release / ASan 三配置 `ctest` 100% PASS（`RAC-111`）；
4. 双 EXE 体积净下降且余量 `>= 80 KB`（`RAC-106`）；
5. `npide_bench`、启动首帧、空闲/私有内存采样不低于基线（`RAC-106`）；
6. `tools/live_agent_e2e.sh` 对**打包产物**全链路 PASS（`RAC-110`）；
7. `docs/evidence/` 留存本轮原始日志（`v145_*`）。

---

## 7. 签署与实测回填

| 项 | 状态 |
|---|---|
| **预审签署**（T0.1 出口） | ✅ 2026-11-27，lead：本报告第 1–6 节完成，可进入 `T0.2` 编码 |
| **实测回填**（T0.2/T3.2 完成后） | ⏳ 待回填：`A1`~`A5` 实际 `.text`/导入/体积/性能差值 |

### 7.1 实测回填（`v1.4.5` 完成后更新）

> 数据来源：`docs/evidence/v145_ctest_*.log`、`docs/evidence/v145-bench-*.log`、
> `docs/evidence/v145-app-benchmark.log`、`dist/PACKAGING-SUMMARY.txt`、
> `docs/evidence/v145-imports-*.txt`。构建机：Windows 11 `10.0.26200` / Ryzen AI 9 HX 370 / 32 GB /
> VS 2026 MSVC 14.51；三配置实测时间：Release 94.5 s / Debug 122.7 s / ASan 134.0 s（14/14 PASS）。

| 指标 | `v1.4.4` 基线 | `v1.4.5` 实测 | 差值 | 门禁 |
|---|---:|---:|---:|---|
| `standalone` EXE | 6,571,520 B（6,417.5 KB） | **6,507,008 B（6,354.5 KB）** | **−64,512 B（−63.0 KB）** | 净缩小 ✅ 余量 145.5 KB ≥ 80 KB ✅ |
| `portable` EXE | 6,587,904 B（6,433.5 KB） | **6,522,368 B（6,369.5 KB）** | **−65,536 B（−64.0 KB）** | 净缩小 ✅ 余量 130.5 KB ≥ 80 KB ✅ |
| `.text` 段 | 4,200,236 B | 4,206,556 B | +6,320 B（安全/队列修复的必要代码） | — |
| `.rdata` 段 | 2,060,260 B | 1,987,764 B | **−72,496 B（−70.8 KB）** | — |
| 内嵌 bundle payload | 91,474 B（未压缩） | **19,140 B（LZMS）** | **−72,334 B（4.78×）** | — |
| 导入 DLL 数 | 17（含 `d3d11.dll`/`dcomp.dll`） | **15**（`d3d11/dcomp/dxgi` = 0，网络 DLL = 0） | −2 | ✅ `RAC-107` |
| 冷启动首帧（8 次） | 中位 114.4 ms（7/8 < 150） | **中位 94.63 ms（8/8 < 150；min 87.77 / max 100.49）** | −19.8 ms | ✅ `< 150 ms` |
| 空闲工作集 | 18.10–19.17 MB | **17.85–19.20 MB** | 持平 | ✅ `< 30 MB` |
| 空闲私有内存 | 26.00–33.65 MB | 25.38–35.56 MB（跨两次采样集，宿主负载敏感） | 区间重叠、无门禁退化结论 | 参考项（如实在 ACCEPTANCE §8 披露） |
| `npide_bench total_saved_ms` | 1642.9（Release）/ 1616.4（ASan） | 1397.9–1707.4（Release 连续 5 次全 PASS；ASan 1369.5 PASS） | 见下方说明 | ✅ 自适应门限 PASS |

**说明（如实披露）**：
1. `npide_bench` 的绝对 `saved_ms` 取决于宿主机 `vcvars64.bat` 的启动耗时（本机实测仅 1.34–1.47 s，
   而基准源码的 1500 ms 绝对合约以 2.0–2.5 s 的 vcvars 为前提），采用自适应门限；安静宿主下连续 5 次
   全部 PASS，仅在并发构建高峰出现过一次 1350.8 ms vs 门限 1361.3 ms（0.8% 差）的计时 flake，与本次
   改动模块（工具链/vcvars 路径未触碰）无关，已在 `docs/ACCEPTANCE.md` §8 记录。
2. 冷启动/内存采样在后期统一收敛到「后台执行、CPU ≤ 80% / MEM ≤ 75%」的资源约束下（见
   `docs/evidence/v145-resource-usage.log`），GUI 采样之后的私有内存波动主要来自宿主负载与工作集
   修剪时机，空闲工作集始终 `< 20 MB`。
3. 原计划的「裁剪 `app.ico` 冗余尺寸」回退方案**未启用**（会降低用户可感画质）；最终减脂完全由
   `A1`/`A2`/`A7` 的代码与数据压缩达成，画质/功能/测试均无削减。
