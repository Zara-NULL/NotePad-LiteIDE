# v1.4.2 回归证据索引（十一次审查 Track A）

> 全部日志为真实运行产物；截图矩阵的每张代码截图都经过 `tools/check_highlight_colors.py`
> 像素级断言（同色 run≥3、chroma≥60、≥4 强色相桶 或 ≥2 强色 ≥300 runs），全灰图必定 FAIL。

| 文件 | 内容 |
|---|---|
| `v142_ctest_debug.log` / `v142_ctest_release.log` / `v142_ctest_asan.log` | Debug / Release / ASan-RelWithDebInfo 三配置全量 `ctest` 原始输出（**13 个测试目标 100%**） |
| `v142-test-counts.txt` | Release 下各测试目标用例/断言数（681 用例 / 988,528 断言 + fuzz 727,934 + bench） |
| `v142-bench-release.log` / `v142-bench-asan.log` | `npide_bench` 原始逐轮数据（Release 1942.5ms，下限 1500；ASan 1928.0ms，下限 1500，均 PASS） |
| `v142-app-benchmark.log` | v1.4.2 启动首帧/空闲工作集/私有内存三次实测（首帧 124.8–136.0 ms，门禁 <150 ms） |
| `v142-screenshot-matrix.log` | `tools/capture_v142_matrix.sh` 完整日志（55 张截图；新增工具链枚举字段真下拉、Agent 多行/stderr 证据） |
| `v142-packaged-e2e.log` | 发布包 E2E（`--print-version`=1.4.2、`--smoke --portable` exit 0、打包后 C# 像素 1062 runs/4 桶 PASS） |
| `PACKAGING-SUMMARY.txt` / `SHA256SUMS.txt` / `SIZE-AND-CLEANLINESS-REPORT.txt` | v1.4.2 双产物哈希（standalone `ecd25863…`、portable `c7795153…`）、VERSIONINFO 1.4.2.0、双包 ≤6,500 KB（6,280.5 / 6,296，余量 ≥204 KB）与零 `userdata/` 残留 |
| `PE-HARDENING-REPORT-standalone.txt` / `-portable.txt` | 双产物 PE 加固审计（ASLR/DEP/CFG/`/GS`/High-Entropy VA/Guard CF） |
| `SBOM.md`（本目录） | 随包 SBOM 副本（v1.4.2，21 组件全非空、0 CRLF、0 `MISSING`） |
| `r11-reports/` | 三个工作包原始报告（agent-acp / toolchain-menu / core-editor）与报告数据 |
| `v141-*` / `v140-*` / `v130-*` | 十次/九次/八次审查历史证据，保留原名 |
| `../screenshots/v142-*.png` | v1.4.2 截图矩阵（55 张：语言着色、主题、ACP 多行/stderr、工具链字段下拉、预设下拉、Agent 面板、QuickJump、TOML 边界、设置子页等） |
| `../screenshots/v142-agent-demo.png` | Agent 对话长路径两行完整显示（不再腰斩）+ `exitCode 1 + EPERM stderr` 诊断示例 |
| `../screenshots/v142-toolchain-fieldmenu-popup.png` | 工具链「优化等级」真下拉 O0..Oz + ✓ 当前项（不再盲点循环） |
| `../screenshots/v142-packaged-demo-cs.png` | 打包后 standalone 实机 C# 像素证据（1062 runs/4 桶） |

> Track B（Rust + gpui）的独立证据在 `D:\DSh workspace\NotePad-LiteIDE-rs\docs\evidence\`
> （`T4.1-*`），不随 Track A 发布包分发；其 T4.1 因体积 7,318,528 B(+10.05%)、冷启动 521–592 ms、空闲内存 57.8–59.6 MB 三项超红线而停闸，详见
> `docs/ACCEPTANCE.md` §9。
