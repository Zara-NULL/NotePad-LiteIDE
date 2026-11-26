# v1.4.3 回归证据索引（十二次审查 + EXT-AGENT-01）

> 全部日志为真实运行产物；截图矩阵的每张代码截图都经过 `tools/check_highlight_colors.py`
> 像素级断言（同色 run≥3、chroma≥60、≥4 强色相桶 或 ≥2 强色 ≥300 runs），全灰图必定 FAIL。

| 文件 | 内容 |
|---|---|
| `v143_ctest_debug.log` / `v143_ctest_release.log` / `v143_ctest_asan.log` | Debug / Release / ASan-RelWithDebInfo 三配置全量 `ctest` 原始输出（**14 个测试目标 100%**，含 `npide_mock_live_agent_client`） |
| `v143-test-counts.txt` | Release 下各测试目标用例/断言数（711 用例 / 989,284 断言 + fuzz 727,934 + bench） |
| `v143-bench-release.log` / `v143-bench-asan.log` | `npide_bench` 原始逐轮数据（Release 1474.1ms，下限 1194.7；ASan 1590.5ms，下限 1463.9，均 PASS） |
| `v143-app-benchmark.log` | v1.4.3 启动首帧/空闲工作集/私有内存 5 次实测（118.3–149.6 ms；最高距 150 ms 门禁 0.38 ms，如实披露） |
| `v143-screenshot-matrix.log` | `tools/capture_v143_matrix.sh` 完整日志（55 张截图，failed=0；新增「AI / ACP」设置页证据） |
| `v143-packaged-e2e.log` | 发布包 E2E（`--print-version`=1.4.3、`--smoke --portable` exit 0、打包后 C# 像素 1062 runs/4 桶 PASS） |
| `v143-live-agent-e2e.log` | **EXT-AGENT-01 打包实测**：默认关闭无 manifest/attach exit 2；开启后 owner-only manifest、direct 管道、`--acp-attach` 子进程、最小化后台（`foreground=0,minimized=1`）三链路完成 initialize→status→open→read→applyEdits→冲突-32010→save→close→越界-32001；ACL/清理/零网络导入 |
| `PACKAGING-SUMMARY.txt` / `SHA256SUMS.txt` / `SIZE-AND-CLEANLINESS-REPORT.txt` | v1.4.3 双产物哈希（standalone `d32ee1b9…`、portable `c85259d6…`）、VERSIONINFO 1.4.3.0、双包 ≤6,500 KB（6,370.5/6,386，余量 129.5/114 KB）与零 `userdata/` 残留 |
| `PE-HARDENING-REPORT-standalone.txt` / `-portable.txt` | 双产物 PE 加固审计（ASLR/DEP/CFG/`/GS`/High-Entropy VA/Guard CF） |
| `SBOM.md`（本目录） | 随包 SBOM 副本（v1.4.3，21 组件全非空、0 CRLF、0 `MISSING`） |
| `r12-reports/` | 三个工作包原始报告（agent-ux / core-fix / live-bridge） |
| `../screenshots/v143-*.png` | v1.4.3 截图矩阵（55 张 + 打包像素证据）与「AI / ACP」设置页（`v143-settings-acp-live.png`） |
| `v142-*` / `v141-*` / `v140-*` / `v130-*` | 历次审查证据，保留原名 |

> Track B（Rust + gpui）已 `CANCELLED`：`NotePad-LiteIDE-rs` 只读保留，本轮 0 改动/0 构建；其历史
> T4.1 验票数据仅作归档，不随本仓库发布物分发。
