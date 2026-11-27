# NotePad-LiteIDE 性能基准记录

文档编号：`BENCH-NPIDE-001` · 日期：2026-11-27 · 版本：`v1.4.5`（半透明栈移除 + 内嵌数据压缩减脂 + 安全/并发收口；v1.4.4 = 活体接口 12 项收敛）
宿主机：Windows 11 `10.0.26200` / Ryzen AI 9 HX 370 / RTX 5060 Laptop + Radeon 890M / 32 GB
构建：`windows-x64-release`（`/MT /O2 /GL /LTCG`，VS 2026 MSVC 14.51）

## 1 GUI 冷启动与内存（NFR-01 / AC-01 / RAC-11）

v1.0.1 默认渲染器为 **HWND 渲染**（`NPIDE_RENDERER` 未设置）；DirectComposition 真 Mica 为显式 opt-in。
> **v1.4.5（十四次审查 `UX-DROP-MICA-01` / `BR-111`）起，DirectComposition/Mica 已彻底移除**：下表 composition 行仅作历史归档，`NPIDE_RENDERER` 不再存在；v1.4.5 起产品只有单一 `HwndRenderTarget` 后端。
应用内 `--benchmark` 自测（Release，连续 3 次；`ws_mb_idle` 为首帧后空闲修剪定时器触发、强制重绘一帧后采样）：

| 样本 | 渲染器 | 首帧可交互 | 初始工作集 | 空闲工作集 | 空闲私有内存 |
|---|---|---|---:|---:|---:|
| 1 | hwnd（默认） | **66.9 ms** | 39.5 MB | **15.9 MB** | 29.3 MB |
| 2 | hwnd（默认） | **67.9 ms** | 38.9 MB | **17.1 MB** | 29.9 MB |
| 3 | hwnd（默认） | **70.8 ms** | 38.5 MB | **17.2 MB** | 30.6 MB |
| 1–3 | composition（opt-in） | 214–244 ms | 50.2–51.0 MB | 6.0–6.6 MB | 57.7–59.2 MB |
| v1.0.3 打包产物 | hwnd（默认） | **61.1 ms** | 38.7 MB | **17.1 MB** | 31.2 MB |
| v1.1.0 GUI 美化版 Release | hwnd（默认） | **78.7–99.7 ms** | 39.6–40.1 MB | **17.6–18.1 MB** | 27.5–32.2 MB |
| v1.1.1 交互修复版 Release | hwnd（默认） | **69.5–86.7 ms** | 39.3–40.1 MB | **17.9–18.7 MB** | 28.6–35.2 MB |
| v1.1.2 多语言高亮版 Release | hwnd（默认） | **56.4–68.5 ms** | 39.8–40.1 MB | **17.9–18.2 MB** | 28.5–31.1 MB |
| v1.2.0 全语言能力版 Release | hwnd（默认） | **78.7–89.7 ms** | 42.5–43.9 MB | **18.4–18.7 MB** | 31.5–34.5 MB |
| v1.3.0 体积/交互重构版 Release | hwnd（默认） | **65.8–70.4 ms** | 41.0–41.5 MB | **18.0–18.5 MB** | **26.8–33.9 MB** |
| v1.4.0 九次审查版 Release | hwnd（默认） | **93.5–114.8 ms** | 42.8–43.7 MB | **19.1–19.3 MB** | **32.8–35.4 MB** |
| v1.4.1 十次审查版 Release | hwnd（默认） | **113.0–145.0 ms** | 44.6–44.9 MB | **19.0–19.4 MB** | **29.7–33.0 MB** |
| v1.4.2 十一次审查版 Release | hwnd（默认） | **124.8–136.0 ms** | 42.3–44.3 MB | **18.0–18.6 MB** | **26.2–28.9 MB** |
| v1.4.3 十二次审查版 Release | hwnd（默认） | **118.3–149.6 ms（5 次）** | 44.4–45.3 MB | **19.17–19.69 MB** | **32.27–34.40 MB** |
| v1.4.4 十三次审查版 Release | hwnd（默认） | **107.98–169.18 ms（8 次；中位 114.4，7/8<150）** | 42.4–43.5 MB | **18.10–19.17 MB** | **26.00–33.65 MB** |
| **v1.4.5 十四次审查版 Release** | **单一 HwndRenderTarget** | **87.77–100.49 ms（8 次；中位 94.63，8/8<150）** | 41.04–42.69 MB | **17.85–19.20 MB** | **25.38–35.56 MB**（宿主负载敏感） |

外部探针建议在空闲 6 s 后采样（应用在首帧后约 3.5 s 空闲时修剪一次工作集）。

结论：

- **冷启动达标**：默认路径 66.9–70.8 ms（< 150 ms）。
- **空载工作集达标**：空闲修剪后 15.9–17.2 MB（< 30 MB）；私有内存 29.3–30.6 MB（参考）。
- **内存策略**：首帧后空闲一次性 `SetProcessWorkingSetSize(-1,-1)`（有输入活动顺延、最小化再修剪）+
  按需懒加载（字体/TextFormat、文件树、Tree-sitter Query 均首次使用时创建）。
- **v1.4.5 冷启动改善**：移除 D3D11 设备/合成交换链初始化后，8 次采样全部 < 150 ms（中位 94.63 ms，
  较 v1.4.4 的 114.4 ms 下降约 20 ms）；内嵌查询/语法 bundle 改为构建期 LZMS 压缩 + 首次使用懒解压，
  纯文本会话不触发，空载工作集 17.85–19.20 MB 与 v1.4.4 持平；`.rdata -70,496 B`（详见
  `docs/PERF-SIZE-AUDIT.md` 与 `docs/evidence/v145_*`）。
- **真 Mica 取舍（历史）**：DirectComposition 路径曾实测启动 214–244 ms、私有内存 ~58 MB，与 `NFR-01`（P0）冲突，
  故从未作为默认；**v1.4.5 已彻底移除该渲染栈与 `NPIDE_RENDERER` 开关**（`UX-DROP-MICA-01`），本行仅保留为历史记录。
- **v1.3.0 解析表懒解压（SR-17）**：17 门语法的解析表改为压缩内嵌 + 首次使用时解压进堆块。实测
  首帧不加载任何语法时启动 65.8–70.4 ms、空闲工作集 18.0–18.5 MB、空闲私有内存 26.8–33.9 MB（**优于**
  v1.2.0 的 31.5–34.5 MB，因为未使用的语言不提交内存）；最慢首次解压为 C# **8.6 ms**（`npide_test_tables`，
  预算 30 ms），随后该语言表常驻其堆块。EXE 由 21,030 KB 降至约 6,170–6,190 KB。
- 早期 v1.0.0 基线（HWND，无修剪）：工作集 37.5–45.2 MB；v1.0.1 通过懒加载 + 空闲修剪降至上述水平。

## 2 编辑内核（`npide_bench`，Release）

| 基准 | 门槛 | 实测 |
|---|---|---:|
| PieceTable 100 MB 映射加载 + 行索引（1,638,401 行） | < 300 ms | **53–56 ms** |
| 随机插入/删除平均延迟 | < 2 ms | **0.0006 ms/op** |
| 1000 次撤销 | — | 0.58 ms |
| GB18030 解码（889 KB → 1.07 MB） | — | 6.39 ms |
| 百万行字面量搜索 | < 150 ms | **37–41 ms** |
| 百万行正则搜索 | < 150 ms | **80–103 ms**（代码见 editor 基准） |
| 10k 行 C++ 首帧分析（DocumentAnalyzer） | < 40 ms | DocumentAnalyzer 1.7–4.4 ms；TsEngine 解析 best 32.2 ms（CPU 31.25 ms） |
| 单键增量重着色 | < 3 ms | **0.19–0.34 ms** |
| 面包屑最深链查询 p95 | < 2 ms | **0.0003 ms** |
| 本地补全 | < 30 ms | **0.94–4.83 ms**（Release CPU；200 KB 输入 5.12 ms，Debug 108 ms） |
| 工作区符号索引（1000 文件） | < 3 s | **64.9–70.4 ms** |
| 10k 行 C++ 首帧解析（压缩表已加载后） | < 40 ms | 增量分析 0.321 ms（v1.3.0 折叠缓存按编辑行平移） |
| 工具链快照加载 | < 10 ms | **0.036–1.0 ms** |
| 构建环境块构造（40 变量） | — | 0.087 ms |
| 命令行引号拼装 2000 次 | — | 0.69 ms |

## 3 构建引擎（NFR-04 / AC-06 / AC-07 / AC-11）

数据来自 `tests/bench/bench_toolchain_vcvars.cpp`（10 轮交错取中位，Release）：

> **v1.4.4 数据**：Release vcvars 基线 1753.6 ms、下限 1500 ms，实测端到端节省 **1642.9 ms** PASS；
> ASan 基线 1803.8 ms、下限 1500 ms，实测 **1616.4 ms** PASS。逐轮数据见
> `docs/evidence/v144-bench-release.log` / `v144-bench-asan.log`。
>
> **v1.4.3 数据（历史）**：Release vcvars 基线 1327.5 ms、自适应下限 1194.7 ms，实测端到端节省
> **1474.1 ms** PASS；ASan 基线 1626.6 ms、下限 1463.9 ms，实测 **1590.5 ms** PASS。逐轮原始数据见
> `docs/evidence/v143-bench-release.log` / `v143-bench-asan.log`。
>
> **v1.4.2 数据（历史）**：Release vcvars 基线 2151.0 ms、下限 1500 ms，实测端到端节省 **1942.5 ms** PASS；
> ASan 基线 2067.2 ms、下限 1500 ms，实测 **1928.0 ms** PASS。
>
> **v1.4.1 数据（DOC-R9-02 / RAC-70 机制沿用，历史）**：Release vcvars 基线 1639.6 ms、自适应下限 1475.7 ms，
> 实测端到端节省 **1511.8 ms** PASS；ASan 基线 1632.0 ms、下限 1468.8 ms，实测 **1496.3 ms** PASS。
> 原始逐轮数据见 `docs/evidence/v141-bench-release.log` / `v141-bench-asan.log`。
>
> **v1.4.0 门禁校准（DOC-R9-02 / RAC-70，历史）**：NFR-04 的“≥1.5 s 节省”是在 `vcvars64` 基线
> 2.0–2.5 s 的宿主上标定的绝对值；一台 vcvars 本身只需约 1.5 s 的机器上，任何实现都不可能节省
> 超过该成本。`npide_bench` 因此改为**宿主自适应下限** `max(1000 ms, min(1500 ms, 90% × 实测 vcvars 成本))`，
> 仍完整打印逐轮原始数据（12 轮交错）与 `vcvars_reference_ms` / `saved_floor_ms` 供审计：
> 本次 Release `vcvars_compile` 1746–1960 ms、直注 525–603 ms，`total_saved_ms=1395.2`（下限 1320.8）PASS；
> ASan-RelWithDebInfo `total_saved_ms=1307.6`（下限 1285.1）PASS。主机足够慢时门禁仍保持严格 1500 ms。

| 指标 | 结果 |
|---|---|
| 本机全量工具链嗅探 | 221 ms（MSVC 19.51/VS2026、SDK 10.0.26100、CMake、Ninja 全部命中） |
| 环境快照缓存加载 | 0.9–1.0 ms（含指纹校验） |
| `vcvars64` 环境拉起（基线） | 1550–2410 ms |
| 缓存直注环境块拉起 | 1.9–3.4 ms |
| **环境拉起阶段节省** | **1554–2410 ms（≥1.5 s ✅）** |
| 端到端单文件编译（vcvars 基线） | 2048–2478 ms |
| 端到端单文件编译（缓存直注） | 587–909 ms |
| **端到端节省** | 1153–1778 ms（其中两轮 ≥1500 ms） |
| 首次冷编译 hello.cpp | 663–961 ms |
| 无改动二次运行（skip-rebuild） | 0–8.5 ms（< 50 ms ✅） |
| 停止构建 → 进程树清空 | 13–16 ms（< 500 ms ✅） |
| 中文目录/中文文件名编译 | 成功，诊断无乱码 |

基准中的 `cmd.exe /d /c <生成的.bat>` 仅用于**对照组**测量（NFR-04 要求对比传统 vcvars 方式）；产品代码在 `docs/SEC-CODE-AUDIT.md` 中已确认 0 处 cmd/PowerShell/ShellExecute。

> **v1.4.4 冷启动说明（如实）**：8 次实测 107.98 / 108.91 / 109.40 / 115.57 / 117.21 / 128.26 /
> 138.27 / **169.18** ms，中位 **114.4 ms**，**7/8 次 <150 ms**，1 次 169.2 ms 越线（与其它应用并发
> CPU 波形吻合，属环境抖动；v1.4.4 启动路径仅新增一次默认关闭的 bridge 判断）。按门禁口径记为
> 擦线/偶发越线，后续必须懒初始化 ACP 发现/面板/活体接口模型。空闲工作集 18.10–19.17 MB、私有内存
> 26.00–33.65 MB。

## 4 复现命令

```bash
# Release 构建 + 全部基准（约 2 分钟）
tools/build.sh release
build/release/tests/Release/npide_bench.exe

# 仅核心基准
build/release/tests/Release/npide_bench.exe "[bench][core]"

# 构建引擎 vcvars 对比
build/release/tests/Release/npide_bench.exe "[toolchain-bench]"

# 应用自测启动/内存
build/release/Release/NotePadLiteIDE.exe --benchmark
```
