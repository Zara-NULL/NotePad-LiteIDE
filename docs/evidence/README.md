# v1.4.5 回归证据索引（十四次审查：半透明彻底舍弃 + 减脂 + 安全收口）

> 全部日志为真实运行产物。v1.4.4 及更早的证据保留原名（`v144_*` / `v143_*` …）并归档
> 于 `archive/v1xx-*`；本目录中的 `PACKAGING-SUMMARY.txt` / `SHA256SUMS.txt` /
> `SIZE-AND-CLEANLINESS-REPORT.txt` / `PE-HARDENING-REPORT-*.txt` / `SBOM.md`
> 已更新为 **v1.4.5** 最新产物，v1.4.4 原件存于 `archive/v144-*`。

| 文件 | 内容 |
|---|---|
| `v145_ctest_debug.log` / `v145_ctest_release.log` / `v145_ctest_asan.log` | Debug / Release / ASan-RelWithDebInfo 三配置全量 `ctest` 原始输出（**14 个测试目标 100% PASS**；94.53 s / 122.70 s / 133.99 s） |
| `v145-test-counts.txt` | Release 下各测试目标用例/断言数（合计 **758 用例 / 1,717,935 断言**） |
| `v145-bench-release.log` / `v145-bench-asan.log` | `npide_bench`（Release `total_saved_ms=1367.0`、ASan `1369.5`，宿主自适应门限 PASS；门禁说明见 ACCEPTANCE §5.3） |
| `v145-app-benchmark.log` | 启动首帧 8 次（**87.77–100.49 ms，中位 94.63，8/8 <150**）与空闲工作集/私有内存采样 |
| `v145-live-agent-e2e.log` | **活体接口打包 E2E（`tools/live_agent_e2e.sh`，17 PASS / 0 FAIL）**：未受信 -32000、工作区逃逸 -32001、openTabs 对象/activeTab null、新建文件+新子目录、fs 整文覆盖 0 残留、dirty -32000、列编辑逐位一致、17MiB 快速拒读、最小化后台编辑、`--acp-attach` 默认/新建、退出清 manifest、网络 DLL 0 |
| `v145-imports-standalone.txt` / `v145-imports-portable.txt` | 双产物导入表（**15 DLL**；`d3d11.dll`/`dcomp.dll`/`dxgi.dll` = 0、网络 DLL = 0）——`UX-DROP-MICA-01` / `RAC-107` 证据 |
| `v145-resource-usage.log` | 后期验证资源监视（5 s 采样：峰值 CPU/MEM；用户要求后期验证仅后台运行，见 ACCEPTANCE §5.4 与 §8 的资源占用如实披露） |
| `v145_verification-summary.txt` | `tools/verify_v145.sh` 全流程摘要（三配置 + 计数 + 基准 + 尺寸/导入表 + E2E + 冷启动） |
| `v145_PACKAGING-SUMMARY.txt` / `v145_SHA256SUMS.txt` / `v145_SIZE-AND-CLEANLINESS-REPORT.txt` | v1.4.5 双产物哈希（standalone `423ec7f5…`、portable `d93b2e43…`）、VERSIONINFO 1.4.5.0、双包 ≤6,500 KB（6,354.5/6,369.5 KB，余量 **145.5/130.5 KB**）与零 `userdata/` 残留 |
| `PE-HARDENING-REPORT-standalone.txt` / `-portable.txt` | 双产物 PE 加固审计（ASLR/DEP/CFG/High-Entropy VA/`/GS`/Guard CF 全 PASS，非系统依赖为空） |
| `SBOM.md`（本目录） | 随包 SBOM 副本（v1.4.5，组件全非空、0 `MISSING`） |
| `r13-reports/` | v1.4.4 三个工作包原始报告（历史归档） |
| `archive/v144-*` | v1.4.4 的打包/PE/尺寸/SBOM 证据原件（历史归档） |
| `../PERF-SIZE-AUDIT.md` | v1.4.5 修订前置体积/性能预审（`RULE-PERF-SIZE-01`）与实测回填 |
| `../screenshots/v144-*.png` | v1.4.4 截图矩阵（55 张 + 打包像素证据）；v1.4.5 移除半透明后端但保留暗色标题栏/圆角/主题外观，未重跑截图矩阵（ACCEPTANCE §8-3 如实披露） |

> Track B 维持 `CANCELLED`：`NotePad-LiteIDE-rs` 只读保留，本轮 0 改动/0 构建。
