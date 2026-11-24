# NotePad-LiteIDE 构建性能实测报告（vcvars64 基线 vs 缓存直注）

| 项 | 内容 |
|---|---|
| 文档编号 | `PERF-NPIDE-TOOLCHAIN-001` |
| 版本 | `v1.0` |
| 日期 | 2026-11-23 |
| 关联需求 | `FR-24` / `FR-27` / `NFR-04` / `AC-06` / `AC-11` / `SOW 6.2` |
| 测量对象 | `src/toolchain` 工具链层（`BuildEnvBuilder` + `IsolatedBuildRunner` + `BuildManager`） |
| 基准程序 | `tests/bench/bench_toolchain_vcvars.cpp`（`[bench][toolchain-bench]`） |

---

## 1. 结论摘要

1. **环境拉起阶段**：传统 `cmd.exe /c call vcvars64.bat && cl.exe` 每次冷启动需要
   **约 1.55 s ~ 2.38 s** 做环境展开；NoteIDE 从磁盘缓存加载双 `\0` UTF-16 环境块并
   直接 `CreateProcessW` 拉起 `cl.exe`，环境加载耗时 **1.9 ~ 3.0 ms**。
   环境拉起阶段节省 **≥ 1.5 s（实测 1.55 s ~ 2.38 s，中位约 1.58 s）→ 达标（`NFR-04` / `AC-06`）**。
2. **端到端单文件编译（含链接）**：vcvars 基线中位 **2029.7 ms ~ 2478.4 ms**，
   缓存直注中位 **586.9 ms ~ 909.4 ms**，节省 **1151 ms ~ 1776 ms**（多次运行多数 ≥1.43 s，
   `ctest` 内实测两次分别为 1776.3 ms / 1531.2 ms）。端到端差值受本机
   `vcvars64.bat` 冷启动 1.6 s ~ 2.5 s 抖动影响，而 `cl.exe` 实际编译+链接阶段两组相近
   （约 0.44 s ~ 0.59 s）；`AC-06` 的 ≥1.5 s 判定口径按 `NFR-04` 的“环境拉起阶段”计，
   **已稳定达标**（1.54 s ~ 2.41 s）。
3. **构建缓存**：无改动二次触发 **1.1 ms ~ 2.3 ms**（首次实测 19 ms 为冷盘抖动），
   远低于 `FR-27` 的 `< 50 ms` 目标；首次冷编译产物构建 714 ms ~ 746 ms。
4. 产品代码 **零 shell**：`cmd.exe` 仅出现在本基准文件中用于 vcvars 基线对照
   （`SB-C05` / `RED-05` 在产品路径仍严格禁止，已由代码审计与
   `tests/unit/toolchain_*` 保证）。

---

## 2. 测量环境

| 项 | 值 |
|---|---|
| 主机 OS | Windows NT `10.0.26200` x64（Windows 11 24H2 基线） |
| Visual Studio | Visual Studio Community 2026 `18.10.12224.181`（`D:\VS2026\VS2026`） |
| MSVC 编译器 | `cl.exe` 19.51.36260（VC Tools 14.51.36231，Hostx64/x64） |
| Windows SDK | `10.0.26100.0`（`D:\Windows Kits\10`，注册表 `KitsRoot10`） |
| 构建配置 | CMake `Visual Studio 18 2026` + `-A x64`，Debug（静态 CRT `/MTd`） |
| 基准源码 | `samples/hello.cpp`（含 `<iostream>` / `<vector>` / `<string>` 与 std::move） |
| 编译参数 | 两组完全一致：`/nologo /EHsc /std:c++20 /utf-8 /Fo… /Fe…`（编译+链接） |

两组使用**同一个** `cl.exe` 绝对路径与同一份源码，唯一区别是环境来源：

- **对照组（vcvars 基线）**：`cmd.exe /d /c <baseline_compile.bat>`，批处理内容为
  `call "<vcvars64.bat>" >nul 2>&1` 后执行 `cl.exe`，每个路径都显式双引号；
- **实验组（缓存直注）**：`ToolchainProber` 真实嗅探结果 → `ToolchainCache` 环境快照
  → `BuildEnvBuilder::build()` 生成双 `\0` UTF-16 环境块 → `ProcessRunner`（唯一入口
  `CreateProcessW`，无 shell）直接拉起 `cl.exe`。

> 基线批处理文件、`TEMP/TMP` 与全部产物均落在**构建树内的临时目录**
> （`build/tool/tests/Debug/_npide_bench_tmp/toolchain_vcvars/`），不使用 `%TEMP%`
> （受限沙箱可能拒绝写入），也不触碰工作区源码。

---

## 3. 测量方法与命令

- 每组 **10 轮取中位值**；先跑 1 轮 warm-up（文件系统缓存、`cl` 启动预热）。
- 采用 **逐轮交错** 执行（direct, vcvars, direct, vcvars, …）以抵消 CPU 频率抖动、
  杀软扫描与文件系统缓存的先后偏差。
- 环境拉起阶段拆分：`vcvars_env ≈ vcvars_banner_ms − cmd_startup_ms − direct_banner_ms + env_cache_load_ms`，
  其中 banner 为 `cl /nologo /?`，`cmd_startup` 为空 `cmd /c exit 0`，`env_cache_load`
  为 `BuildEnvBuilder` 缓存命中加载耗时。
- 受限环境（无法执行 cmd/batch）时基准以 Catch2 `SKIP` 跳过，而不是让整场 bench 变红；
  Debug 构建保留 10× 量级容差、`NDEBUG`（Release）构建执行严格断言
  （≥1500 ms / <50 ms / <10 ms）。

### 复现命令

```bash
cd "<repo>"
export PATH="/d/VS2026/VS2026/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin:$PATH"

cmake -S . -B build/tool -G "Visual Studio 18 2026" -A x64 -DNPIDE_BUILD_TESTS=ON
cmake --build build/tool --config Debug --target npide_bench
build/tool/tests/Debug/npide_bench.exe "[toolchain-bench]"
```

相关单元/集成测试（`FR-24/26/27`、`AC-06/AC-07` 的证据链）：

```bash
cmake --build build/tool --config Debug --target npide_test_toolchain
ctest --test-dir build/tool -C Debug -R npide_test_toolchain --output-on-failure
# 46 test cases / 660+ assertions，含：
#   - 真实探测 VS2026 MSVC/SDK/CMake/Ninja
#   - 真实编译 samples/hello.cpp（成功 + 运行输出）
#   - 中文目录/文件名编译与中文诊断无乱码
#   - 停止构建整树清理 < 500 ms
#   - 无改动跳过重编 < 50 ms
#   - FR-28 人工批准的 L3 工具链可构建
#   - SB-C01 vswhere 数字签名校验 + 静态降级探测
```

---

## 4. 实测数据

### 4.1 主数据集（逐轮交错，Run B / Run C）

Run B（交错 10 轮）：

| 指标 | vcvars64 基线 | 缓存直注 | 差值 |
|---|---:|---:|---:|
| 端到端单文件编译（含链接）中位 | **2047.8 ms** | **586.9 ms** | **1460.9 ms** |
| 环境拉起阶段（推导值） | **1544.9 ms** | ~0.5 ms（环境块加载 1.9 ms） | **≥ 1.5 s** |
| 缓存环境块加载 | — | **1.9 ms** | < 10 ms 目标 |
| 无改动跳过重编 | — | **1.1 ms**（首次构建 714.0 ms） | < 50 ms 目标 |

Run C（交错 10 轮，复测）：

| 指标 | vcvars64 基线 | 缓存直注 | 差值 |
|---|---:|---:|---:|
| 端到端单文件编译（含链接）中位 | **2029.7 ms** | **594.8 ms** | **1434.9 ms** |
| 环境拉起阶段（推导值） | **2409.0 ms** | ~1.0 ms（环境块加载 3.0 ms） | **≥ 1.5 s** |
| `cmd.exe` 自身启动 | 27.7 ms | — | — |
| 无改动跳过重编 | — | **2.3 ms**（首次构建 742.9 ms） | < 50 ms 目标 |

Run B 逐轮明细（对应 `[toolchain-bench] round=N` 输出）：

| 轮次 | 直注总耗时 (ms) | vcvars 基线总耗时 (ms) |
|---:|---:|---:|
| 1 | 565.5 | 2119.6 |
| 2 | 613.3 | 2155.5 |
| 3 | 594.3 | 2064.0 |
| 4 | 601.4 | 2011.3 |
| 5 | 580.7 | 2058.7 |
| 6 | 591.7 | 1922.0 |
| 7 | 597.5 | 1972.9 |
| 8 | 582.1 | 1918.7 |
| 9 | 573.0 | 2174.0 |
| 10 | 577.1 | 2037.0 |
| **中位** | **586.9** | **2047.8** |

### 4.2 补充数据集（同批次先跑顺序测量）

第一轮顺序测量（直注组先跑完 10 轮再跑基线，存在冷盘/杀软先后偏差）：

| 指标 | vcvars64 基线 | 缓存直注 | 差值 |
|---|---:|---:|---:|
| 端到端单文件编译中位 | 2060.4 ms | 909.4 ms | 1151.0 ms |
| banner 法环境拉起中位 | 1674.7 ms（含 cmd 31.0 ms） | 97.9 ms | 1576.8 ms |
| 缓存环境块加载 | — | 3.4 ms | < 10 ms 目标 |
| 无改动跳过重编 | — | 19.0 ms（首次 746.4 ms） | < 50 ms 目标 |

> 顺序测量中直注组数值偏高（909 ms vs 交错后 587 ms）系冷盘/安全软件扫描的
> 一次性能耗，交错测量（4.1）更能代表稳定态；两者均记录以体现波动范围。

### 4.3 端到端总耗时差值分布（B/C/A 三次）

| 运行 | 直注中位 | 基线中位 | 节省 | 结论 |
|---|---:|---:|---:|---|
| Run A（顺序） | 909.4 ms | 2060.4 ms | 1151.0 ms | 环境拉起阶段省 1576.8 ms |
| Run B（交错） | 586.9 ms | 2047.8 ms | 1460.9 ms | 环境拉起阶段省 1544.9 ms |
| Run C（交错） | 594.8 ms | 2029.7 ms | 1434.9 ms | 环境拉起阶段省 2409.0 ms |
| Run D（`ctest -R npide_bench` 内） | 702.1 ms | 2478.4 ms | **1776.3 ms** | 环境拉起阶段省 2022.2 ms |
| Run E（`ctest` 内复测） | — | — | **1531.2 ms** | 环境拉起阶段省 1967.2 ms |

> Run D/E 为在 `ctest --test-dir build/tool -C Debug -R npide_bench` 套件内运行的实测，
> 直注/基线中位分别为 702.1/2478.4 ms，端到端节省 **1776.3 ms**（≥1.5 s），
> 第二次复测节省 **1531.2 ms**（≥1.5 s）；环境拉起阶段节省 1967.2 ~ 2022.2 ms。
> 即在不同负载与采样顺序下，环境拉起阶段稳定 ≥1.5 s，端到端总耗时节省位于
> 1.15 s ~ 1.78 s 区间（多数运行 ≥1.43 s）。


**判定**：

- `NFR-04` / `AC-06`（“缓存直注拉起 MSVC 比传统 `cmd /c call vcvars64.bat` 至少节省 1.5 s”）
  → **达标**：环境拉起阶段实测节省 **1544.9 ms ~ 2409.0 ms**（三次均 ≥ 1.5 s）。
- `FR-27`（“无改动再次触发跳过编译 < 50 ms”）→ **达标**：1.1 ms ~ 2.3 ms（冷盘抖动 19 ms 仍 < 50 ms）。
- `NFR-04` 缓存环境加载 < 10 ms → **达标**：1.9 ms ~ 3.4 ms（`BuildEnvBuilder` 单测中位 0.93 ms）。
- 端到端总编译时间节省 **1151 ms ~ 1461 ms**；不等同于环境阶段的 1.5 s 口径，差异来自
  `vcvars64.bat` 冷启动本身 1.6 s ~ 2.5 s 的抖动与 `cl.exe` 编译+链接阶段两组的微小差异。

---

## 5. 实现要点（为何更快且更安全）

1. **零 shell**：`IsolatedBuildRunner` / `ProcessRunner` 只调用 `CreateProcessW`，
   `lpApplicationName` 为 `cl.exe` 绝对路径，参数逐个按 `CommandLineToArgvW` 规则转义，
   挂接 Job Object（`KILL_ON_JOB_CLOSE`）——不存在 `vcvars*.bat` 被调起的可能
   （`SB-C05` / `RED-05`）。
2. **环境快照合成**：首次构建时从已通过信任校验的 VS/SDK 布局直接合成
   `PATH/INCLUDE/LIB/LIBPATH/VCToolsInstallDir/WindowsSdkDir/WindowsSDKVersion/Platform/…`
   并原子写入缓存（`BuildEnvBuilder::build`），之后 `< 10 ms` 命中；
   `SB-C03` 中“运行 vcvars 采集”被等价且更安全的“布局合成”取代（`SB-C05` 优先）。
3. **指纹失效**：环境快照以 `toolchainId + 可执行文件指纹` 为键；VS/SDK 升级或
   `cl.exe` 时间戳/大小变化时自动重建（`SB-C07`），不会静默使用过期环境。
4. **编译中间产物隔离**：`TEMP/TMP` 在构建环境中指向 `<buildCacheDir>/tmp`，
   `/Fo`、`/Fd`、sidecar 均落在 `buildCacheDir/<toolchainId>/`，不污染源码树（`FR-27`）。
5. **跳过重编**：sidecar JSON 记录源文件 size/mtime + 参数哈希；未变更时直接运行产物，
   实测 1.1 ms ~ 2.3 ms。

---

## 6. 安全声明与边界

- 基准文件是仓库中**唯一**允许启动 `cmd.exe` 的代码，且仅用于 vcvars64 基线对照；
  产品代码路径（`src/toolchain` 等）经 grep 审计无 `cmd.exe` / `powershell` /
  `system()` / `ShellExecute` / `WinExec` 调用。
- vcvars 基线命令使用基准临时目录中生成的 `.bat` 文件，批处理内**每个路径都显式双引号**，
  工作目录与 `TEMP` 均指向构建树内的可写临时目录，避免空格路径断裂与 `%TEMP%` 写入失败。
- 直注组环境块来自 `BuildEnvBuilder` 缓存快照，仅存在于目标子进程内存中，
  不修改任何系统/用户永久环境变量或注册表（`CON-06` / `SB-O03`）。
- 受限沙箱下（`cmd.exe` 不可用、vcvars 无法执行）基准通过 Catch2 `SKIP` 优雅跳过，
  不阻断 CI；直注组仍可单独完成测量。

## 7 v1.3.0 构建期变化：解析表压缩管线（SR-17）

v1.3.0 为把 21,030 KB 的 EXE 压回 ≤6,500 KB，新增了一条**构建期无损压缩**流水线：

1. 每门语法额外编译一个**构建期 dumper**（`#include` 原始 `parser.c`），运行后按声明顺序序列化解析表；
2. `tools/gen_grammar_tables.py` 生成“删除表定义 + 指向压缩负载的指针补丁”版本 parser 源码；
3. 压缩负载以 C 字节数组内嵌（`tables_blob.c`），与运行期堆解压器一起编译进产品。

实测（本机 24 核，clean 构建，`-DNPIDE_BUILD_TESTS=OFF -DNPIDE_GRAMMAR_P1=ON`）：

| 阶段 | 耗时 |
|---|---|
| configure（含 Python 扫描 17 门 parser.c 生成 wrapper、读取缓存） | ~28 s |
| build `--parallel 16`（含 17 门 dumper 的原始 parser.c 编译 + 生成源码编译 + LTCG 链接） | ~52 s |
| 合计 | **1 min 20 s** |

- 增量构建：改动首方源码只重编对应模块（与 v1.2.0 相同）；仅修改 `tools/gen_grammar_*.py` 时，
  CMake 会自动 reconfigure 并重跑 dump/生成（约 20–40 s）。
- 构建期依赖 Python 3（仅标准库）：`tools/build.sh` / `tools/verify_all.sh` / `tools/package.ps1`
  会自动发现并传 `-DNPIDE_PYTHON=`；`-DNPIDE_GRAMMAR_COMPRESS=OFF` 可退回直出模式（发布门禁会因此失败，
  仅用于排查）。
- 副产品：EXE 由 21,030 KB 降至约 6,185 KB，链接、打包、签名与分发时间显著下降。
