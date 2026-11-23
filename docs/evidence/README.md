# v1.0.3 回归证据索引

| 文件 | 内容 |
|---|---|
| `v103_ctest_debug.log` / `v103_ctest_release.log` / `v103_ctest_asan.log` | Debug / Release / ASan 三配置全量 `ctest`（8 目标，100% 通过） |
| `packaging.log` | v1.0.3 双产物构建 + PE 审计 + 打包日志 |
| `PACKAGING-SUMMARY.txt` | v1.0.3 双产物 SHA256、PE 审计结论、双形态差异证明 |
| `SHA256SUMS.txt` | v1.0.3 双产物目录与 zip 全量校验和 |
| `PE-HARDENING-REPORT-standalone.txt` / `PE-HARDENING-REPORT-portable.txt` | 双产物 PE 加固审计（VERSIONINFO 1.0.3.0） |
| `v103-opensettings-e2e.log` | 发布包实机 E2E：`--portable --open-settings` 首次运行物化 `userdata/config.json`（用户报障场景） |
| `../screenshots/v103-workspace.png` | 工作区文件树名称完整可见 |
| `../screenshots/v103-single-file.png` | 单文件错误态：状态栏徽标/盾牌/工具链省略号 |
| `../screenshots/v103-dpi150.png` / `v103-dpi200.png` | 150% / 200% DPI 布局与状态栏零叠压 |
| `../screenshots/v103-settings.png` | `工具→设置…`：首次运行自动物化的格式化 `config.json` |
