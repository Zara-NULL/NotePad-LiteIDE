# NotePad-LiteIDE 性能基准记录

文档编号：`BENCH-NPIDE-001` · 日期：2026-11-23 · 版本：`v1.2.0`（GUI 美化 + 真实多语言高亮/引用感知）
宿主机：Windows 11 `10.0.26200` / Ryzen AI 9 HX 370 / RTX 5060 Laptop + Radeon 890M / 32 GB
构建：`windows-x64-release`（`/MT /O2 /GL /LTCG`，VS 2026 MSVC 14.51）

## 1 GUI 冷启动与内存（NFR-01 / AC-01 / RAC-11）

v1.0.1 默认渲染器为 **HWND 渲染**（`NPIDE_RENDERER` 未设置）；DirectComposition 真 Mica 为显式 opt-in。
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

外部探针建议在空闲 6 s 后采样（应用在首帧后约 3.5 s 空闲时修剪一次工作集）。

结论：

- **冷启动达标**：默认路径 66.9–70.8 ms（< 150 ms）。
- **空载工作集达标**：空闲修剪后 15.9–17.2 MB（< 30 MB）；私有内存 29.3–30.6 MB（参考）。
- **内存策略**：首帧后空闲一次性 `SetProcessWorkingSetSize(-1,-1)`（有输入活动顺延、最小化再修剪）+
  按需懒加载（字体/TextFormat、文件树、Tree-sitter Query 均首次使用时创建）。
- **真 Mica 取舍**：DirectComposition 路径启动 214–244 ms、私有内存 ~58 MB，与 `NFR-01`（P0）冲突，
  故不作为默认；`NPIDE_RENDERER=composition` 可启用（功能与渲染均验证正常）。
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
| 本地补全 | < 30 ms | **0.94–4.83 ms** |
| 工作区符号索引（1000 文件） | < 3 s | **64.9–70.4 ms** |
| 工具链快照加载 | < 10 ms | **0.036–1.0 ms** |
| 构建环境块构造（40 变量） | — | 0.087 ms |
| 命令行引号拼装 2000 次 | — | 0.69 ms |

## 3 构建引擎（NFR-04 / AC-06 / AC-07 / AC-11）

数据来自 `tests/bench/bench_toolchain_vcvars.cpp`（10 轮交错取中位，Release）：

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
