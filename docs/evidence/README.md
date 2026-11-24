# v1.1.2 回归证据索引（六次审查整改）

| 文件 | 内容 |
|---|---|
| `v112_ctest_debug.log` / `v112_ctest_release.log` / `v112_ctest_asan.log` | Debug / Release / ASan 三配置全量 `ctest`（9 目标，100% 通过） |
| `v112-screenshot-matrix.log` | 真点击截图矩阵日志（4 设置子页互异、浅色/高对比/深色互异、真实点击菜单弹窗存在、`.cs` 高亮图非空 断言 PASS） |
| `packaging.log` | v1.1.2 双产物构建 + PE 审计 + 打包日志 |
| `PACKAGING-SUMMARY.txt` / `SHA256SUMS.txt` | 双产物独立 SHA256 与打包摘要 |
| `PE-HARDENING-REPORT-*.txt` | 双产物 PE 加固审计（VERSIONINFO 1.1.2.0） |
| `v112-opensettings-e2e.log` | 发布包实机 E2E（首次 --open-settings 物化 config.json） |
| `v112-contrast-report.txt` | 5 套主题 23 项 syntax 对比度报告（HC 8.65 ≥7.0，其余 ≥4.51） |
| `../screenshots/v112-demo-cs.png` | **C# 语法高亮**（#region/@逐字串/raw/插值/现代关键字）— RAC-33/34 |
| `../screenshots/v112-demo-cs-contrast.png` | **High Contrast 纯黑底语法可读**（RAC-37） |
| `../screenshots/v112-statusbar-encoding-menu-popup.png` | 真实鼠标点击状态栏编码菜单持久显示（RAC-36） |
| `../screenshots/v112-menu-click-popup.png` | 真实点击顶部菜单持久弹窗（FUNC-R6-06 回归） |
| `../screenshots/v112-settings-{appearance,editor,intel,toolchain}.png` | 真实点击切换的 4 个设置子页 |
| `../screenshots/v112-{workspace-dark,workspace-light,workspace-contrast,welcome-dark}.png` | 深/浅/高对比主题 + 欢迎页（版本 v1.1.2） |
| `../screenshots/v112-{dpi150,dpi200}.png` / `v112-panel-*.png` / `v112-toolchain*-popup.png` | DPI 矩阵 / 底部 3 子选项卡 / 工具链管理器 |
