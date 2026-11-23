# NotePad-LiteIDE 性能基准记录

文档编号：`BENCH-NPIDE-001` · 日期：2026-11-23 · 版本：`v1.0.0`
宿主机：Windows 11 `10.0.26200` / Ryzen AI 9 HX 370 / RTX 5060 Laptop + Radeon 890M / 32 GB
构建：`windows-x64-release`（`/MT /O2 /GL /LTCG`，VS 2026 MSVC 14.51）

## 1 GUI 冷启动与内存（NFR-01 / AC-01）

`NotePadLiteIDE.exe --benchmark` 自测量（Release，连续 3 次，均创建窗口并完成首帧）：

| 样本 | 首帧可交互 | 工作集 |
|---|---:|---:|
| 1 | 61.7 ms | 37.9 MB |
| 2 | 58.0 ms | 37.7 MB |
| 3 | 57.5 ms | 37.5 MB |

外部 PowerShell 探针（含 `Start-Process` 约 45 ms 固有开销，连续 3 次）：

| 样本 | 窗口可见 | 工作集 | 私有内存 |
|---|---:|---:|---:|
| 1 | 115.2 ms | 45.2 MB | 26.6 MB |
| 2 | 95.7 ms | 41.3 MB | 29.1 MB |
| 3 | 89.6 ms | 41.0 MB | 27.0 MB |

结论：

- **冷启动达标**（<150 ms，实测 57–62 ms 自测 / 90–115 ms 含测量开销）。
- **工作集未完全达标**（目标 <30 MB；实测工作集 37.5 MB，私有内存 26–29 MB）。构成以 Direct2D WARP 表面与 DWrite 字体共享页为主；按需求单口径不含外部 LSP 子进程。
- 启动优化手段：默认使用 Direct2D 软件光栅化（`D2D1_RENDER_TARGET_TYPE_SOFTWARE`）。在同一宿主机上硬件设备创建耗时 176–194 ms、占用 +27.6 MB，软件光栅化创建仅 24.5 ms、+6.5 MB。可用环境变量 `NPIDE_D2D_MODE=hw` 强制硬件、`=default` 交回 D2D 自主选择。

## 2 编辑内核（`npide_bench`，Release）

| 基准 | 门槛 | 实测 |
|---|---|---:|
| PieceTable 100 MB 映射加载 + 行索引（1,638,401 行） | < 300 ms | **53–56 ms** |
| 随机插入/删除平均延迟 | < 2 ms | **0.0006 ms/op** |
| 1000 次撤销 | — | 0.58 ms |
| GB18030 解码（889 KB → 1.07 MB） | — | 6.39 ms |
| 百万行字面量搜索 | < 150 ms | **37–41 ms** |
| 百万行正则搜索 | < 150 ms | **80–103 ms**（代码见 editor 基准） |
| 10k 行 C++ 首帧分析（DocumentAnalyzer） | < 40 ms | TsEngine 30.9 ms（best）；DocumentAnalyzer 见 `docs/ACCEPTANCE.md` §5 |
| 单键增量重着色 | < 3 ms | **0.19–0.34 ms** |
| 面包屑最深链查询 p95 | < 2 ms | **0.0003 ms** |
| 本地补全 | < 30 ms | **0.94–4.83 ms** |
| 工作区符号索引（1000 文件） | < 3 s | **64.9 ms** |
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
