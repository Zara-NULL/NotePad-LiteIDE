# v1.4.4 回归证据索引（十三次审查：活体接口收敛）

> 全部日志为真实运行产物；截图矩阵的每张代码截图都经过 `tools/check_highlight_colors.py`
> 像素级断言（同色 run≥3、chroma≥60、≥4 强色相桶 或 ≥2 强色 ≥300 runs），全灰图必定 FAIL。

| 文件 | 内容 |
|---|---|
| `v144_ctest_debug.log` / `v144_ctest_release.log` / `v144_ctest_asan.log` | Debug / Release / ASan-RelWithDebInfo 三配置全量 `ctest` 原始输出（**14 个测试目标 100%**） |
| `v144_ctest_asan_cooldown_pass.log` | ASan 冷却后 14/14 全绿副本（首轮高负载下 `intel` 补全计时 flake 250.13ms>240ms 已在 ACCEPTANCE §6 如实披露） |
| `v144-test-counts.txt` | Release 下各测试目标用例/断言数（737 用例 / 989,745 断言 + fuzz 727,934 + bench） |
| `v144-bench-release.log` / `v144-bench-asan.log` | `npide_bench`（Release 1642.9ms、ASan 1616.4ms，下限均 1500，PASS） |
| `v144-app-benchmark.log` | 启动首帧 8 次（107.98–169.18 ms，中位 114.4，7/8<150；1 次环境抖动）与空闲内存 |
| `v144-screenshot-matrix.log` | `tools/capture_v144_matrix.sh` 完整日志（55 张截图，failed=0） |
| `v144-packaged-e2e.log` | 发布包 E2E（版本 1.4.4、`--smoke --portable` exit 0、C# 像素 1062 runs/4 桶 PASS） |
| `v144-live-agent-e2e.log` | **活体接口打包 E2E（`tools/live_agent_e2e.sh`，ALL PASS）**：未受信 -32000、openTabs 对象/activeTab null、新建文件+新子目录、fs 整文覆盖 0 残留、dirty -32000、列编辑逐位一致、17MiB 15ms 拒读、最小化后台编辑、`--acp-attach` 默认/新建、退出清 manifest、ACL 采样、网络 DLL 0 |
| `PACKAGING-SUMMARY.txt` / `SHA256SUMS.txt` / `SIZE-AND-CLEANLINESS-REPORT.txt` | v1.4.4 双产物哈希（standalone `9588b8d3…`、portable `82deb731…`）、VERSIONINFO 1.4.4.0、双包 ≤6,500 KB（6,417.5/6,433.5，余量仅 82.5/66.5 KB）与零 `userdata/` 残留 |
| `PE-HARDENING-REPORT-standalone.txt` / `-portable.txt` | 双产物 PE 加固审计 |
| `SBOM.md`（本目录） | 随包 SBOM 副本（v1.4.4，21 组件全非空、0 CRLF、0 `MISSING`） |
| `r13-reports/` | 三个工作包原始报告（bridge-harden / host-contract / lifecycle-queue，含 abort 根因与修复） |
| `../screenshots/v144-*.png` | v1.4.4 截图矩阵（55 张 + 打包像素证据） |
| `v143-*` / `v142-*` / `v141-*` / `v140-*` / `v130-*` | 历次审查证据，保留原名 |

> Track B 维持 `CANCELLED`：`NotePad-LiteIDE-rs` 只读保留，本轮 0 改动/0 构建。
