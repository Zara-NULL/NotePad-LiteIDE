# v1.2.0 回归证据索引（七次审查整改）

| 文件 | 内容 |
|---|---|
| `v120_ctest_debug.log` / `v120_ctest_release.log` / `v120_ctest_asan.log` | Debug / Release / ASan 三配置全量 `ctest`（9 目标，100% 通过） |
| `v120-screenshot-matrix.log` | 真点击 + 多语言截图矩阵日志，含 `tools/check_highlight_colors.py` 像素色彩断言（全灰必 FAIL） |
| `packaging.log` / `PACKAGING-SUMMARY.txt` / `SHA256SUMS.txt` | v1.2.0 双产物构建、哈希与打包摘要 |
| `PE-HARDENING-REPORT-*.txt` | 双产物 PE 加固审计（VERSIONINFO 1.2.0.0） |
| `v120-opensettings-e2e.log` | 发布包实机 E2E（首次设置/config 物化） |
| `../screenshots/v120-demo-{cs,py,go,rs,js,ts,yaml,toml}.png` | 10 门语言真实着色（像素断言 PASS） |
| `../screenshots/v120-demo-{sh,sql}-hc.png` | Shell/SQL High Contrast 下着色（像素断言 PASS） |
| `../screenshots/v120-demo-cs-contrast.png` | High Contrast 语法可读性 |
| `../screenshots/v120-menu-click-popup.png` / `v120-statusbar-encoding-menu-popup.png` | 真实鼠标点击菜单/状态栏弹层持久显示 |
| `../screenshots/v120-settings-{appearance,editor,intel,toolchain}.png` | 真实点击切换的 4 个设置子页 |
| `../screenshots/v120-workspace-{dark,light,contrast}.png` / `v120-welcome-dark.png` | 主题矩阵与欢迎页 |
| `../screenshots/v120-panel-*.png` / `v120-toolchain*.png` / `v120-dpi150/200.png` | 面板/工具链/DPI 回归 |
