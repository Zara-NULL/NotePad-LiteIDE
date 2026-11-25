# v1.4.0 回归证据索引（九次审查整改）

> 全部日志为真实运行产物；截图矩阵的每张代码截图都经过 `tools/check_highlight_colors.py`
> 像素级断言（同色 run≥3、chroma≥60、≥4 强色相桶 或 ≥2 强色 ≥300 runs），全灰图必定 FAIL。

| 文件 | 内容 |
|---|---|
| `v140-verification-summary.txt` | 九次审查整改验证摘要（三配置 CTest、bench、截图矩阵、打包、体积与未验证项） |
| `v140_ctest_debug.log` / `v140_ctest_release.log` / `v140_ctest_asan.log` | Debug / Release / ASan-RelWithDebInfo 三配置全量 `ctest` 原始输出（**13 个测试目标 100%**，含 `npide_test_tables_concurrency` / `npide_test_acp` / `npide_mock_acp_agent`） |
| `v140-test-counts.txt` | Release 下各测试目标用例/断言数（578 用例 / 978,480 断言 + fuzz 727,934） |
| `v140-bench-release.log` / `v140-bench-asan.log` | `npide_bench` 原始逐轮数据与宿主自适应下限（Release 1395.2/1320.8、ASan 1307.6/1285.1，均 PASS） |
| `v140-screenshot-matrix.log` | `tools/capture_v140_matrix.sh` 完整日志（48 张截图、像素色桶断言、折叠+滚屏、LSP/Agent 面板、字体下拉滚动差异、折叠前后差异、设置 4 子页互异） |
| `v140-packaged-e2e.log` | 发布包 E2E（`--print-version`=1.4.0、`--smoke --portable` exit 0、打包后 C# 像素断言 1062 runs/4 桶 PASS） |
| `PACKAGING-SUMMARY.txt` / `SHA256SUMS.txt` / `SIZE-AND-CLEANLINESS-REPORT.txt` | v1.4.0 双产物哈希（standalone `48aea70d…`、portable `14ce5531…`）、VERSIONINFO 1.4.0.0、双包 ≤6,500 KB（6,434 / 6,454.5）与零 `userdata/` 残留 |
| `PE-HARDENING-REPORT-standalone.txt` / `-portable.txt` | 双产物 PE 加固审计（ASLR/DEP/CFG/`/GS`/High-Entropy VA/Guard CF） |
| `SBOM.md`（本目录） | 随包 SBOM 副本（v1.4.0，0 CRLF 撕裂） |
| `v130-*` 归档 | 八次审查（v1.3.0）历史证据，保留原名于本目录 |
| `../screenshots/v140-demo-{cs,py,go,rs,js,ts,yaml,toml}.png` | 8 门语言真实着色（像素断言 PASS，C# 1062 runs/4 hue buckets） |
| `../screenshots/v140-demo-{sh,sql}.png` / `v140-demo-{sh,sql}-hc.png` | 暗色与 High Contrast 下 Shell/SQL 着色（暗色基线也纳入断言） |
| `../screenshots/v140-demo-toml.png` | TOML 1.0 亮色/暗色着色（585 runs/4 桶） |
| `../screenshots/v140-fold-collapsed.png` / `v140-fold-expanded.png` | 折叠前后差异（真实点击行号槽箭头路径） |
| `../screenshots/v140-fold-collapsed-scrolled.png` | 折叠第 7 行后 PageDown×3 滚到 63–89 行仍渲染代码（CORE-R9-01 白屏回归证据，522 runs/3 桶 PASS） |
| `../screenshots/v140-lsp-panel.png` / `v140-agent-panel.png` | LSP 诊断面板（逐语言状态/手动路径/重启）与 ACP Agent 助手面板（流式消息/权限卡入口） |
| `../screenshots/v140-font-dropdown-popup.png` / `-popup-scrolled.png` | 设置页字体真下拉 + 滚轮滚动（两图内容不同） |
| `../screenshots/v140-tab-overflow.png` / `v140-tab-all-dropdown-popup.png` | 25 标签溢出控制区 + “全部标签 v” 下拉 |
| `../screenshots/v140-shortcut-map-popup.png` | ANSI-104 交互键盘图（含 0 键帽 / 冲突方向选择） |
| `../screenshots/v140-settings-toolchain.png` | 结构化多编译预设 UI（预设下拉 + 字段化编辑） |
| `../screenshots/v140-packaged-demo-cs.png` | 打包后 standalone 实机像素证据（1062 runs/4 桶） |
