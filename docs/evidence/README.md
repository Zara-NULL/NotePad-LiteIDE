# v1.1.1 回归证据索引（五次审查整改）

| 文件 | 内容 |
|---|---|
| `v111_ctest_debug.log` / `v111_ctest_release.log` / `v111_ctest_asan.log` | Debug / Release / ASan 三配置全量 `ctest`（9 目标，100% 通过） |
| `v111-verification-summary.txt` | 验证流水线汇总（构建/测试/CLI/自检/基准） |
| `v111-gui-smoke.txt` | GUI 隐藏窗口冒烟矩阵（settings/panels/toolchain/find/menu-capture/自检 exit 0） |
| `v111-screenshot-matrix.log` | 真点击截图矩阵运行日志（4 设置子页互异 / 浅色·高对比独立 / 真点击菜单弹窗存在 断言 PASS） |
| `packaging.log` | v1.1.1 双产物构建 + PE 审计 + 打包日志 |
| `PACKAGING-SUMMARY.txt` | 双产物 SHA256、PE 审计结论、双形态差异证明 |
| `SHA256SUMS.txt` | 双产物目录与 zip 全量校验和 |
| `PE-HARDENING-REPORT-*.txt` | 双产物 PE 加固审计（VERSIONINFO 1.1.1.0） |
| `v111-opensettings-e2e.log` | 发布包实机 E2E：首次 `--open-settings` 自动物化 config.json（无 0x2 弹窗） |
| `../screenshots/v111-menu-click-popup.png` | **真实鼠标点击**顶部菜单后持久显示的自绘菜单（FUNC-R5-01 回归证据） |
| `../screenshots/v111-settings-{appearance,editor,intel,toolchain}.png` | 真实点击切换的 4 个设置子页（互异） |
| `../screenshots/v111-settings-preset-release.png` | Debug/Release 预设真实联动（Release 主色高亮 + 状态栏提示） |
| `../screenshots/v111-panel-{output,problems,search}.png` | 底部面板 3 子选项卡（Problems 右胶囊短名+行列） |
| `../screenshots/v111-{workspace-dark,workspace-light,workspace-contrast,welcome-dark}.png` | 深色/浅色/高对比主题 + 欢迎页最近文件 |
| `../screenshots/v111-{dpi150,dpi200}.png` | 150%/200% DPI 布局 |
| `../screenshots/v111-toolchain(-popup).png` / `v111-findbar.png` | 工具链管理器 / 查找替换条 |
