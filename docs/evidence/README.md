# v1.0.1 回归证据索引

| 文件 | 内容 |
|---|---|
| `final3_ctest_debug.log` / `final3_ctest_release.log` / `final3_ctest_asan.log` | Debug / Release / ASan 三配置全量 `ctest`（8 目标，100% 通过） |
| `verification-console.log` | 最终验证流水线：Release `--benchmark` 两种渲染器采样、DPI 150%/200% 截图采集、IME 自检、单实例自检 |
| `asan-real-lsp-skip.log` | ASan 下真实 LuaLS 用例（宿主负载导致诊断等待超时时按外部依赖 SKIP 的日志） |
| `packaging.log` | 双产物构建 + PE 审计 + 打包日志 |
| `PACKAGING-SUMMARY.txt` | 双产物 SHA256、PE 审计结论、双形态差异证明 |
| `SHA256SUMS.txt` | 双产物目录与 zip 全量校验和 |
| `../screenshots/v101-*.png` | 视觉回归截图（单文件/批处理/工作区/150%/200%） |
