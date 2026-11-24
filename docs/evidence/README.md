# v1.1.0 回归证据索引（GUI 美化专项）

| 文件 | 内容 |
|---|---|
| `v110_ctest_debug.log` / `v110_ctest_release.log` / `v110_ctest_asan.log` | Debug / Release / ASan 三配置全量 `ctest`（9 目标，100% 通过，含新增 `npide_test_ui`） |
| `v110-verification-summary.txt` | 验证流水线汇总（构建/测试/CLI 契约/GUI 冒烟矩阵/基准/截图/发布包 E2E） |
| `v110-gui-smoke.txt` | GUI 隐藏窗口冒烟矩阵（settings/panels/toolchain/find/menu-capture/self-tests 全部 exit 0） |
| `packaging.log` | v1.1.0 双产物构建 + PE 审计 + 打包日志 |
| `PACKAGING-SUMMARY.txt` | 双产物 SHA256、PE 审计结论、双形态差异证明 |
| `SHA256SUMS.txt` | 双产物目录与 zip 全量校验和 |
| `PE-HARDENING-REPORT-standalone.txt` / `PE-HARDENING-REPORT-portable.txt` | 双产物 PE 加固审计（VERSIONINFO 1.1.0.0） |
| `../screenshots/v110-workspace-dark.png` | 工作区：文件树缩进参考线/选中态/快捷按钮 + 编辑器 + 状态栏安全圆点 |
| `../screenshots/v110-welcome-dark.png` | 空态欢迎页：品牌徽标 + 4 快捷卡 + 最近文件 + 快捷键提示 |
| `../screenshots/v110-workspace-light.png` / `v110-workspace-contrast.png` | 浅色（Warm Paper Light）与高对比（High Contrast）主题 |
| `../screenshots/v110-settings-{appearance,editor,intel,toolchain}.png` | 图形化设置选项卡 4 子页 |
| `../screenshots/v110-panel-{output,problems,search}.png` | 底部面板 3 子选项卡（输出/问题/搜索结果） |
| `../screenshots/v110-toolchain-popup.png` | 工具链管理器三子区（L1 徽章/活动态/预设与自定义参数） |
| `../screenshots/v110-menu-dark(-popup).png` | 全自绘主题菜单（勾选/快捷键/禁用/最近文件） |
| `../screenshots/v110-findbar.png` | 悬浮查找替换条（ChevronUp 修复/折叠/药丸） |
| `../screenshots/v110-dpi150.png` / `v110-dpi200.png` | 150% / 200% DPI 布局无溢字 |
