# v1.4.1 回归证据索引（十次审查整改）

> 全部日志为真实运行产物；截图矩阵的每张代码截图都经过 `tools/check_highlight_colors.py`
> 像素级断言（同色 run≥3、chroma≥60、≥4 强色相桶 或 ≥2 强色 ≥300 runs），全灰图必定 FAIL。

| 文件 | 内容 |
|---|---|
| `v141_ctest_debug.log` / `v141_ctest_release.log` / `v141_ctest_asan.log` | Debug / Release / ASan-RelWithDebInfo 三配置全量 `ctest` 原始输出（**13 个测试目标 100%**，含 ACP、MockLSP/ACP、并发表加载） |
| `v141-test-counts.txt` | Release 下各测试目标用例/断言数（647 用例 / 981,985 断言 + fuzz 727,934） |
| `v141-bench-release.log` / `v141-bench-asan.log` | `npide_bench` 原始逐轮数据与宿主自适应下限（Release 1511.8/1475.7、ASan 1496.3/1468.8，均 PASS） |
| `v141-app-benchmark.log` | v1.4.1 启动首帧/空闲工作集/私有内存三次实测（首帧 113.0–145.0 ms，门禁 <150 ms） |
| `v141-screenshot-matrix.log` | `tools/capture_v141_matrix.sh` 完整日志（51 张截图；新增预设下拉上翻、Agent 快捷设置、QuickJump 双栏、TOML 边界证据；像素色桶断言全 PASS） |
| `v141-packaged-e2e.log` | 发布包 E2E（`--print-version`=1.4.1、`--smoke --portable` exit 0、打包后 C# 像素断言 1062 runs/4 桶 PASS） |
| `PACKAGING-SUMMARY.txt` / `SHA256SUMS.txt` / `SIZE-AND-CLEANLINESS-REPORT.txt` | v1.4.1 双产物哈希（standalone `cf6ed25b…`、portable `49dddaef…`）、VERSIONINFO 1.4.1.0、双包 ≤6,500 KB（6,240.0 / 6,254.5，余量 ≥245 KB）与零 `userdata/` 残留 |
| `PE-HARDENING-REPORT-standalone.txt` / `-portable.txt` | 双产物 PE 加固审计（ASLR/DEP/CFG/`/GS`/High-Entropy VA/Guard CF） |
| `SBOM.md`（本目录） | 随包 SBOM 副本（v1.4.1，21 组件全非空、0 CRLF、0 `MISSING`） |
| `v140-*` / `v130-*` | 九次/八次审查历史证据，保留原名于本目录 |
| `../screenshots/v141-*.png` | v1.4.1 截图矩阵（51 张：语言着色、主题、预设下拉上翻、Agent 面板、QuickJump、TOML 边界、设置子页、菜单/弹层等）与打包后像素证据 |
| `../screenshots/v141-toolchain-presets-popup.png` | 工具链管理器预设下拉在顶层绘制并向上展开（不再被底部动作按钮遮挡） |
| `../screenshots/v141-quickjump.png` | QuickJump 双栏：左侧 `文件:行号` 完整、右侧相对路径省略号裁剪 |
| `../screenshots/v141-toml-edge.png` | `12:xx` / `07:3` / 未闭合引号样例的高亮渲染（旧版此处越界崩溃） |
| `../screenshots/v141-agent-panel.png` | Agent 助手快捷设置栏（Profile/探测/预设/权限入口）+ 无重叠布局 |
| `../screenshots/v141-packaged-demo-cs.png` | 打包后 standalone 实机 C# 像素证据（1062 runs/4 桶） |
