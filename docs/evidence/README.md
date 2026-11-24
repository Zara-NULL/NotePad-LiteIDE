# v1.3.0 回归证据索引（八次审查整改）

> 全部日志为真实运行产物；截图矩阵的每张代码截图都经过 `tools/check_highlight_colors.py`
> 像素级断言（同色 run≥3、chroma≥60、≥4 强色相桶），全灰图必定 FAIL。

| 文件 | 内容 |
|---|---|
| `v130-verification-summary.txt` | `tools/verify_all.sh` 全流程摘要（三配置构建/CTest、体积门禁、自检、benchmark、截图矩阵、打包 E2E、dist 洁净度） |
| `v130_ctest_debug.log` / `v130_ctest_release.log` / `v130_ctest_asan.log` | Debug / Release / ASan 三配置全量 `ctest` 原始输出（10 个测试目标；Release/ASan 的 `npide_bench` 阈值说明见 ACCEPTANCE §5.3） |
| `v130-screenshot-matrix.log` | `tools/capture_v130_matrix.sh` 完整日志（30+ 截图、像素色桶断言、字体下拉滚动差异、折叠前后差异、设置 4 子页互异） |
| `v130-bench-release-retry*.log` | `npide_bench` 在安静环境的复跑原始数据（vcvars 对比，宿主基线变化说明） |
| `packaging.log` / `PACKAGING-SUMMARY.txt` / `SHA256SUMS.txt` | v1.3.0 双产物构建、哈希与打包摘要（VERSIONINFO 1.3.0.0） |
| `SIZE-AND-CLEANLINESS-REPORT.txt` | 双包 EXE ≤6,500 KB 门禁 + 解压目录零 `userdata/`/日志残留 |
| `PE-HARDENING-REPORT-standalone.txt` / `-portable.txt` | 双产物 PE 加固审计（ASLR/DEP/CFG/`/GS`/High-Entropy VA/Guard CF） |
| `v130-opensettings-e2e.log` | 发布包实机 E2E（首次设置/config 物化 + 打包后 C# 像素断言） |
| `../screenshots/v130-demo-{cs,py,go,rs,js,ts,yaml,toml}.png` | 8 门语言真实着色（像素断言 PASS，C# 1062 runs/4 hue buckets） |
| `../screenshots/v130-demo-{sh,sql}.png` / `v130-demo-{sh,sql}-hc.png` | 暗色与 High Contrast 下 Shell/SQL 着色（暗色基线也纳入断言） |
| `../screenshots/v130-font-dropdown-popup.png` / `-popup-scrolled.png` | 设置页字体真下拉 + 滚轮滚动（两图内容不同） |
| `../screenshots/v130-tab-overflow.png` / `v130-tab-all-dropdown-popup.png` | 25 标签溢出控制区 + “全部标签 v” 下拉 |
| `../screenshots/v130-shortcut-map-popup.png` | 可自定义快捷键的 ANSI-104 交互键盘图（45/74 已绑定） |
| `../screenshots/v130-fold-expanded.png` / `v130-fold-collapsed.png` | 真实折叠（第 7 行收起为 `⋯ 18 行`，行号 7→26） |
| `../screenshots/v130-menu-click-popup.png` / `v130-statusbar-encoding-menu-popup.png` | 真实鼠标点击菜单/状态栏弹层持久显示 |
| `../screenshots/v130-settings-{appearance,editor,intel,toolchain}.png` | 真实点击切换的 4 个设置子页（互异） |
| `../screenshots/v130-workspace-{dark,light,contrast}.png` / `v130-welcome-dark.png` | 主题矩阵与欢迎页 |
| `../screenshots/v130-panel-*.png` / `v130-toolchain*.png` / `v130-dpi150/200.png` | 面板 / 工具链 / DPI 回归 |
| `../screenshots/v130-packaged-demo-cs.png` | **发布包**（standalone）实机 C# 着色像素断言 PASS |
| `archive/` | 历史轮次证据（v1.0.x / v1.1.x / v1.2.0 的 ctest、截图、打包记录），只作追溯，不代表当前状态 |
