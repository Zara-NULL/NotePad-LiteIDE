# NotePad-LiteIDE — 第三方依赖 SBOM 清单

文档编号：`SBOM-NPIDE-001` · 版本：`v1.0` · 生成时间：2026-11-23T09:34:19Z

> 全部依赖均以源码形式 vendor 于 `third_party/`，离线可复现构建（NFR-10）。
> 版本以 Git tag/Release 锁定，SHA256 为源码压缩包哈希（SB-L05）。

## 1 许可证准入结论（SB-L04）

| 组件 | 版本/标签 | 许可证 | 准入 | SHA256（前 16 位） |
|---|---|---|---|---|
| `tree-sitter` | `v0.25.10` | MIT | 允许（宽松协议） | `ad5040537537012b` |
| `tree-sitter-c` | `v0.24.2` | MIT | 允许（宽松协议） | `2eeb4db31f8fa086` |
| `tree-sitter-cpp` | `v0.23.4` | MIT | 允许（宽松协议） | `7a2c55afe3028f41` |
| `tree-sitter-lua` | `v0.5.0` | MIT | 允许（宽松协议） | `cf01b93f4b61b96a` |
| `tree-sitter-json` | `v0.24.8` | MIT | 允许（宽松协议） | `acf6e8362457e819` |
| `tree-sitter-cmake` | `v0.7.6` | MIT | 允许（宽松协议） | `388129103b886be0` |
| `tree-sitter-powershell` | `v0.26.6` | MIT | 允许（宽松协议） | `ef50282d95bb66fa` |
| `tree-sitter-markdown` | `v0.5.4` | MIT | 允许（宽松协议） | `481ce2c1cce7b113` |
| `nlohmann_json` | `v3.12.0` | MIT | 允许（宽松协议） | `4b92eb0c06d10683` |
| `catch2` | `v3.8.1` | BSL-1.0 | 允许（宽松协议） | `18b3f70ac80fccc3` |
| `pcre2` | `pcre2-10.45` | BSD-3-Clause WITH PCRE2-exception | 允许（宽松协议） | `35ce7d21f511c4a8` |
| `tree-sitter-batch` | `v0.11.1` | MIT | 允许（宽松协议） | `01a3b1b7a1dd210f` |

## 2 完整源码哈希

```text
tree-sitter sha256=ad5040537537012b16ef6e1210a572b927c7cdc2b99d1ee88d44a7dcdc3ff44c url=https://codeload.github.com/tree-sitter/tree-sitter/tar.gz/refs/tags/v0.25.10
tree-sitter-c sha256=2eeb4db31f8fa0865e45488503d13403923bcb485a1bdb637abff8c42dd97364 url=https://codeload.github.com/tree-sitter/tree-sitter-c/tar.gz/refs/tags/v0.24.2
tree-sitter-cpp sha256=7a2c55afe3028f4105f25762ea58cc16537d1f5a1dcd9cca90410b3cd5d46051 url=https://codeload.github.com/tree-sitter/tree-sitter-cpp/tar.gz/refs/tags/v0.23.4
tree-sitter-lua sha256=cf01b93f4b61b96a6d27942cf28eeda4cbce7d503c3bef773a8930b3d778a2d9 url=https://codeload.github.com/tree-sitter-grammars/tree-sitter-lua/tar.gz/refs/tags/v0.5.0
tree-sitter-json sha256=acf6e8362457e819ed8b613f2ad9a0e1b621a77556c296f3abea58f7880a9213 url=https://codeload.github.com/tree-sitter/tree-sitter-json/tar.gz/refs/tags/v0.24.8
tree-sitter-cmake sha256=388129103b886be0f2191c9ddda6ddcee1e21c284838a0e86cc538431c6759c3 url=https://codeload.github.com/uyha/tree-sitter-cmake/tar.gz/refs/tags/v0.7.6
tree-sitter-powershell sha256=ef50282d95bb66fac71e0ae65308358a5f4bd1da1606cb01149b201eb92c42c5 url=https://codeload.github.com/airbus-cert/tree-sitter-powershell/tar.gz/refs/tags/v0.26.6
tree-sitter-markdown sha256=481ce2c1cce7b1130bc8455c186052bd0fa461f1ff488666994c6a3da7fca2ac url=https://codeload.github.com/tree-sitter-grammars/tree-sitter-markdown/tar.gz/refs/tags/v0.5.4
nlohmann_json sha256=4b92eb0c06d10683f7447ce9406cb97cd4b453be18d7279320f7b2f025c10187 url=https://codeload.github.com/nlohmann/json/tar.gz/refs/tags/v3.12.0
catch2 sha256=18b3f70ac80fccc340d8c6ff0f339b2ae64944782f8d2fca2bd705cf47cadb79 url=https://codeload.github.com/catchorg/Catch2/tar.gz/refs/tags/v3.8.1
pcre2 sha256=35ce7d21f511c4a81d7079164077d25fbc41af00f19e1b547801df905c5f0fab url=https://codeload.github.com/PCRE2Project/pcre2/tar.gz/refs/tags/pcre2-10.45
tree-sitter-batch sha256=01a3b1b7a1dd210ff05c42324ab95a29294a4a7a38ac848498ad5727fa702054 url=https://codeload.github.com/wharflab/tree-sitter-batch/tar.gz/refs/tags/v0.11.1
```

## 3 拒绝清单说明

- 未引入任何 **GPL / AGPL** 传染性协议组件。
- LGPL 组件数量：0。
- 全部依赖均为可直接静态链接的宽松协议源码（MIT / BSD / Apache-2.0 / BSL-1.0）。

## 4 构建与复现

```text
tools/fetch_dependencies.sh   # 重新拉取并校验（可选，third_party 已 vendor）
tools/build.sh release        # /MT 静态 CRT 发布构建
tools/package.ps1             # 单 exe 版 + 便携绿包版 + SHA256SUMS
```
