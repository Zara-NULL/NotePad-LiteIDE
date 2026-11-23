# CORE-PERF：core 层性能实测与行索引优化记录

> 任务：`task-7`（AC-01 / NFR-01 / NFR-03）
> 范围：`src/core`（PieceTable 行索引、ThreadPool 头文件告警修复）、`tests/unit/core_*`、`tests/bench/bench_core_*`
> 结论：**Release 下 100 MB 文件"映射加载 + 首次行索引（至可滚动）" = 51–64 ms（冷首开）/ 43–50 ms（热）**，满足 AC-01 `< 300 ms`（约 5 倍余量）；100 MB 懒索引本身 43–50 ms（优化前 99.7 ms），Debug 下由 585.5 ms 降至 79.8 ms。

---

## 1. 测试环境

| 项 | 值 |
|---|---|
| OS | Windows 11 x64，NT 10.0.26200 |
| CPU | AMD Ryzen AI 9 HX 370（12 核 / 24 线程） |
| 工具链 | Visual Studio 2026 18.10（MSVC 14.51.36231），CMake `Visual Studio 18 2026` 生成器，x64 |
| 配置 | **Release**：`/O2 /GL /LTCG /OPT:REF /OPT:ICF /MT`（工程预设，静态 CRT）；对照 Debug：`/Od /RTC1 /MTd` |
| 测试数据 | 内存映射文件、文件系统为 D:（NVMe），数据由基准程序在**当前工作目录**下生成并清理 |

> 说明：本机 DSH 受限沙箱会拒绝从 workspace 启动的进程写 `%TEMP%`，因此基准程序与单元测试统一使用"工作区当前目录优先、`%TEMP%` 回退"的 scratch 目录（`npide-bench-core/` 等），不影响产品代码路径。

## 2. 构建与运行命令

```powershell
$env:PATH="D:\VS2026\VS2026\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin;"+$env:PATH

# Release 构建（build/core-rel 为本任务专用目录）
cmake -S . -B build/core-rel -G "Visual Studio 18 2026" -A x64 -DNPIDE_BUILD_TESTS=ON
cmake --build build/core-rel --config Release --target npide_core_obj      # 快速迭代
cmake --build build/core-rel --config Release --target npide_test_core
cmake --build build/core-rel --config Release --target npide_bench

# 单元/性能回归（Release）
ctest --test-dir build/core-rel -C Release -R npide_test_core --output-on-failure

# core 专项性能基准（隐藏 tag，不进入普通 ctest；数字直接打印到 stdout）
build/core-rel/tests/Release/npide_bench.exe "[bench-core]"
```

基准文件：`tests/bench/bench_core_perf.cpp`（5 个隐藏用例，tag `[bench-core]`）：
1. 100 MB 映射加载 + 懒行索引 + 视口读取 + `positionAt/offsetAt`；
2. 10 MB 映射加载 + 懒行索引；
3. 1 MB 单行压缩文本（长行保护）；
4. GB18030（10 MB UTF-8 ↔ 9.56 MB GB18030）探测/解码/编码；
5. 随机插入/删除延迟。

回归门槛（新增，未放宽既有断言）：
- `tests/unit/core_piece_table_test.cpp` 的 100 MB 用例新增 **Release 专用**断言：`load+construct+首次 lineCount < 300 ms`、`lineCount < 250 ms`（Debug 不启用，避免 /Od 下误报）；
- `tests/bench/bench_core_perf.cpp`：100 MB 冷总 < 300 ms、10 MB 冷总 < 100 ms、1 MB 单行热加载 < 20 ms 且索引 < 5 ms、GB18030 detect < 50 ms / decode < 300 ms、随机编辑平均 < 2 ms/op。

## 3. 本次改动（优化前后对比的关键）

### 3.1 行索引构建重写（`src/core/PieceTable.cpp::RebuildLineStarts`）

优化前：逐字节 `if ('\n') ... else if ('\r') ...` 分支扫描，100 MB 需扫描 1 亿次分支；Debug 585.5 ms、Release 99.7 ms。

优化后：
1. **预分配**：按 `length/64 + 16` 估算行数 `reserve`（100 MB 稠密日志约 164 万行 → 13.1 MB，避免反复扩容）；
2. **LF 快路径**：先对每个 piece 做一次 `memchr('\r')` 判断是否含 CR；绝大多数源码/日志只有 LF/CRLF，此时退化为**每行一次 `memchr('\n')`** 的线性扫描，无逐字节分支；
3. **CR/CRLF 通用路径**：仅在确实含 CR 的 piece 上启用；按 LF 切分"行段"，只在行段内 `memchr('\r')`，保证单遍 `O(n)`（死循环风险：不得对每行全尾扫描 `\r`，否则退化为 O(n²)）；
4. 跨 piece 的 CR（piece 末字节为 CR、下一 piece 以 LF 开始）通过 `CharAtRaw` 前瞻判定，语义与逐字节实现完全一致（LF / CR / CRLF / EOF CR / 连续 CR）。

不变式：行索引用 `vector<Size>` 承载；一旦构建，后续编辑仍走原有 **增量 splice** 路径（编辑本身不重建索引）；`lineIndexValid=false` 时下一次行查询才重建。

### 3.2 ThreadPool 头 `submit()` 的 `/GL` 告警修复（`src/core/ThreadPool.hpp`）

Release LTCG 代码生成阶段报 `warning C4702: 无法访问的代码`（`ThreadPool.hpp` 内 `submit` 的 try/catch 方案）。改为 `std::packaged_task`（本身就是异常→future 的捕获点），删除手写 try/catch：
```cpp
auto task = std::make_shared<std::packaged_task<Result()>>(std::forward<F>(fn));
std::future<Result> future = task->get_future();
post([task]() { (*task)(); });
```
签名、语义（含异常传递、worker 不被异常拖垮）不变，Release LTCG 构建告警清零。

## 4. Release 实测数据

> 数据来自 `build/core-rel/tests/Release/npide_bench.exe "[bench-core]"`（每项 3 次采样取中位；"冷"为进程内首次打开且页缓存为冷/首次触盘，与 UI 首次打开文件等价；"热"为同一进程内后续重复打开，仅反映 mmap/缓存开销）。
> 多次运行区间已标注，括号内为典型值。

### 4.1 100 MB 纯文本日志（1,638,401 行，行长 64 B，`\n` 结尾）

| 指标 | Release 实测 | 门槛 | 结果 |
|---|---:|---:|---|
| 冷首开：`LoadFileBytes`（mmap）+ `PieceTable` 构造 | **8.1–10.6 ms** | — | ✅ |
| 热加载（重复打开，命中页缓存） | 0.16–0.58 ms | — | — |
| 首次 `lineCount()`（懒索引，164 万行） | **42.9–49.9 ms**（典型 43 ms） | < 250 ms | ✅ |
| **冷首开总量：加载 + 构造 + 首次行索引（→ 首帧可滚动）** | **51–64 ms**（典型 57 ms） | **< 300 ms（AC-01）** | ✅ 约 5 倍余量 |
| 热总量 | 43–50 ms | < 300 ms | ✅ |
| 行索引吞吐 | 35k–38k 行/ms（100 MB / ~43 ms） | — | — |
| 视口读取 `textRange(4 KB)` 平均 | **0.6–0.7 µs/次** | — | ✅ |
| `positionAt` + `offsetAt` 平均 | < 0.01 µs/次 | — | ✅ |

### 4.2 10 MB 纯文本日志（163,841 行）

| 指标 | Release 实测 | 门槛 |
|---|---:|---:|
| 冷首开加载 + 构造 | 9.1–11.5 ms | — |
| 首次 `lineCount()` | 4.2–5.4 ms | — |
| 冷总（→ 可滚动） | **13.8–16.6 ms** | < 100 ms ✅ |
| 热总 | 4.6–5.4 ms | — |

### 4.3 1 MB 单行压缩文本（minified，1 MiB 单行 + 结尾 LF）

| 指标 | Release 实测 | 门槛/说明 |
|---|---:|---|
| 冷首开加载（8 MB 阈值下走 copy 路径，含首次触盘/杀软扫描） | 19.9–24.6 ms | — |
| 热加载（重复打开） | **0.36–0.52 ms** | < 20 ms ✅ |
| 首次 `lineCount()` | **0.06–0.12 ms**（仅 2 行） | < 5 ms ✅ |
| 长行视口窗口读取 `textRange(4 KB)` | **0.1–0.3 µs/次** | < 50 µs ✅ |

### 4.4 GB18030 数据（10.49 MB UTF-8 ↔ 9.56 MB GB18030，含中文/ASCII 混合行）

| 指标 | Release 实测 | 门槛 |
|---|---:|---:|
| `DetectEncoding`（BOM→严格 UTF-8→UTF-16 启发→GB18030 校验） | **2.74–2.95 ms** | < 50 ms ✅ |
| `DecodeToUtf8`（GB18030 → UTF-8，含 EOL/元数据统计） | **40.4–42.1 ms** | < 300 ms ✅ |
| `EncodeFromUtf8`（UTF-8 → GB18030，严格可表示校验） | 40.1–41.0 ms | < 300 ms ✅ |

### 4.5 随机编辑延迟（~800 KB / 20k 行文本，2000 次随机 insert/erase）

| 指标 | Release | Debug | 门槛 |
|---|---:|---:|---:|
| 平均每次 insert/erase | **3.4–3.8 µs** | 39–41 µs | < 2 ms ✅ |

## 5. 优化前后对比

| 场景 | 优化前（Release） | 优化后（Release） | 提升 |
|---|---:|---:|---:|
| 100 MB 首次行索引（1,638,401 行） | 99.7 ms | **42.9–49.9 ms** | ≈ 2.0–2.3× |
| 100 MB 冷首开总量（加载+索引） | ≈ 109–110 ms | **51–64 ms** | ≈ 1.7–2.1× |
| 100 MB 首次行索引（**Debug**，对照） | 585.5 ms | **79.8 ms** | ≈ 7.3× |
| ThreadPool `submit` Release LTCG 告警 | `warning C4702` | **0 warning** | — |

> 100 MB 冷总耗时仍远低于 300 ms，即使 Debug 构建也已在 ~90 ms 量级；Release 产品构建余量约 5 倍，满足 NFR-01 "首帧可交互 < 150 ms" 中 core 层的预算（大文件场景下 UI 渲染/首帧布局仍占其余预算）。

## 6. 验收判定

- **AC-01**（100 MB 文件打开至首屏可滚动 < 300 ms）：Release 冷首开 **51–64 ms** ✅（其中 100 MB 映射零拷贝，文本可立即读取；行索引一次构建后增量维护）；
- **NFR-01**（冷启动首帧 < 150 ms / 常驻内存）：100 MB 文件 core 层占用 ≈ 映射 100 MB（虚拟/按需分页，不复制文本）+ 行索引数组 ≈ 13 MB（`8 B × 164 万行`），无整文件内存拷贝；小文件（< 8 MB）走 copy 路径，无 mmap 开销；
- **NFR-03**（1 MB 单行 / 畸形大文件不卡死）：1 MB 单行文本索引 0.06 ms、视口 4 KB 窗口读取 0.1–0.3 µs；> 100 KB 行由上层按 `limits::kLongLineBytes` 降级为窗口化绘制即可流畅；
- 单元测试：Release `npide_test_core` **85 cases / 966,929 assertions 全绿**（ctest 4.83 s）；Debug 同样全绿。

## 7. UI 集成建议（大文件首帧打开与滚动如何使用行索引）

1. **打开流程（推荐顺序）**：`AppPaths::resolveWithFallback` → `LoadFileBytes(path, 8 MB, &err)` → `PieceTable(mapping)` → **一次性 `lineCount()`（100 MB 实测 43–50 ms）** → 构建视图。Release 下该步骤与 8–11 ms 加载合计 51–64 ms，可直接在打开路径同步完成；无需为 100 MB 级别的文件引入异步索引接口（`PieceTable.hpp` 公共契约保持稳定）。
2. **首帧优先级**：若未来要在打开时进一步压缩首帧，可在 `lineCount()` 之前先用 `chunkAt(0)`/`textRange(0, N)` 绘制第一屏文本（映射是零拷贝的，文本立即可读），行索引随后在同一事件循环内完成，再刷新行号/滚动条；当前数据表明不值得为此增加复杂度。
3. **滚动/命中**：滚动条与视口统一走 `lineOfOffset()`（对 `lineStarts` 二分，1.6M 行 < 0.01 µs）→ `lineStart/lineEnd/lineRawEnd` 取内容区间 → `forEachChunk()`/`textRange()` 取可见区字节（零拷贝分段，4 KB 读取 0.6 µs）。**不要**对整行调用 `lineText()`（会复制整行，长行尤其危险）。
4. **长行保护**：单行 > `limits::kLongLineBytes`（100 KB）时跳过 shaping/AST/折叠，仅按 `textRange(offset, maxVisibleBytes)` 窗口化截取当前视口列范围；1 MB 单行实测窗口读取 0.1–0.3 µs，可放心逐帧窗口化。
5. **大文件降级（> 20 MB / > 50 万行）**：按 NFR-03/CON-07 关闭 Tree-sitter 全量 AST、自动语法纠错、跨文件索引与 LSP 同步，仅保留映射 + 行索引 + 视口浅层高亮；行索引仍可正常使用（100 MB 索引构建后常驻 13 MB）。
6. **线程与并发**：`PieceTable` **非线程安全**（头文件约定 UI 线程独占）。行索引构建应在打开文件的 UI 线程完成（实测预算内）；后台消费者请使用 `TextDocument::snapshot()` 的不可变字符串快照，不要跨线程访问同一 `PieceTable`。
7. **编辑后**：索引一旦构建，编辑只做 `vector` 增量 splice（在受影响行之后 memmove），不会触发全量重建；`undo/redo` 同样增量维护。`reset()`（重新加载）会失效索引，下次行查询时按上述优化路径重建。
8. **内存预估**：100 MB 文件 ≈ 100 MB 映射（按需分页，常驻工作集远小于此）+ 13 MB 行索引；10 MB ≈ 10 MB + 1.3 MB。状态栏如需显示行数，`lineCount()` 是 O(1)（已构建后）。
9. **未来可选扩展**（本次未做，公共头未改）：若后续支持 > 1 GB 文件，可在 `PieceTable` 增加 `lineIndexState()/ensureLineIndexAsync()`（building 状态 + 估算行数），UI 在索引完成前用估算行数绘制滚动条、用字节偏移滚动；当前 100 MB 数据无需该接口。

## 8. 复现与注意事项

- 基准/单元测试 scratch 目录均创建于**当前工作目录**（Release ctest 的工作目录为 `build/core-rel/tests/Release`），运行后自动清理；100 MB 数据只写本地磁盘，不联网。
- `npide_bench.exe` 不带参数运行会执行全部 bench（含 editor/toolchain 场景，耗时更长）；本任务只运行 `"[bench-core]"`（5 个隐藏用例，约 1–2 秒，含 100 MB 文件生成）。
- 冷/热读数受页缓存与杀软实时扫描影响，同一机器多次运行波动约 ±15%；文档表格取 3 次采样的中位/区间，不影响门槛判定（最差冷总 64 ms 仍 < 300 ms）。
