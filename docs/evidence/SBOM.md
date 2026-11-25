# NotePad-LiteIDE — 第三方依赖 SBOM 清单

文档编号：`SBOM-NPIDE-001` · 版本：`v1.4.0` · 生成时间：2026-11-25T11:03:47Z

> 全部依赖均以源码形式 vendor 于 `third_party/`，离线可复现构建（NFR-10）。
> 版本以 Git tag/Release 锁定，SHA256 为源码压缩包哈希（SB-L05）。
> v1.3.0 起 `tree-sitter-markdown-inline`（未引用的废弃 P1 语法）已从依赖空间移除（SIZE-R8-01）。

## 1 许可证准入结论（SB-L04）

| 组件 | 版本/标签 | 许可证 | 准入 | SHA256（前 16 位） |
|---|---|---|---|---|
| `tree-sitter sha256=ad5040537537012b16ef6e1210a572b927c7cdc2b99d1ee88d44a7dcdc3ff44c url=https://codeload.github.com/tree-sitter/tree-sitter/tar.gz/refs/tags/v0.25.10` | `` | MISSING | 允许（宽松协议） | `` |
| `tree-sitter-c sha256=2eeb4db31f8fa0865e45488503d13403923bcb485a1bdb637abff8c42dd97364 url=https://codeload.github.com/tree-sitter/tree-sitter-c/tar.gz/refs/tags/v0.24.2` | `` | MISSING | 允许（宽松协议） | `` |
| `tree-sitter-cpp sha256=7a2c55afe3028f4105f25762ea58cc16537d1f5a1dcd9cca90410b3cd5d46051 url=https://codeload.github.com/tree-sitter/tree-sitter-cpp/tar.gz/refs/tags/v0.23.4` | `` | MISSING | 允许（宽松协议） | `` |
| `tree-sitter-lua sha256=cf01b93f4b61b96a6d27942cf28eeda4cbce7d503c3bef773a8930b3d778a2d9 url=https://codeload.github.com/tree-sitter-grammars/tree-sitter-lua/tar.gz/refs/tags/v0.5.0` | `` | MISSING | 允许（宽松协议） | `` |
| `tree-sitter-json sha256=acf6e8362457e819ed8b613f2ad9a0e1b621a77556c296f3abea58f7880a9213 url=https://codeload.github.com/tree-sitter/tree-sitter-json/tar.gz/refs/tags/v0.24.8` | `` | MISSING | 允许（宽松协议） | `` |
| `tree-sitter-cmake sha256=388129103b886be0f2191c9ddda6ddcee1e21c284838a0e86cc538431c6759c3 url=https://codeload.github.com/uyha/tree-sitter-cmake/tar.gz/refs/tags/v0.7.6` | `` | MISSING | 允许（宽松协议） | `` |
| `tree-sitter-powershell sha256=ef50282d95bb66fac71e0ae65308358a5f4bd1da1606cb01149b201eb92c42c5 url=https://codeload.github.com/airbus-cert/tree-sitter-powershell/tar.gz/refs/tags/v0.26.6` | `` | MISSING | 允许（宽松协议） | `` |
| `tree-sitter-markdown sha256=481ce2c1cce7b1130bc8455c186052bd0fa461f1ff488666994c6a3da7fca2ac url=https://codeload.github.com/tree-sitter-grammars/tree-sitter-markdown/tar.gz/refs/tags/v0.5.4` | `` | MISSING | 允许（宽松协议） | `` |
| `nlohmann_json sha256=4b92eb0c06d10683f7447ce9406cb97cd4b453be18d7279320f7b2f025c10187 url=https://codeload.github.com/nlohmann/json/tar.gz/refs/tags/v3.12.0` | `` | MISSING | 允许（宽松协议） | `` |
| `catch2 sha256=18b3f70ac80fccc340d8c6ff0f339b2ae64944782f8d2fca2bd705cf47cadb79 url=https://codeload.github.com/catchorg/Catch2/tar.gz/refs/tags/v3.8.1` | `` | MISSING | 允许（宽松协议） | `` |
| `pcre2 sha256=35ce7d21f511c4a81d7079164077d25fbc41af00f19e1b547801df905c5f0fab url=https://codeload.github.com/PCRE2Project/pcre2/tar.gz/refs/tags/pcre2-10.45` | `` | MISSING | 允许（宽松协议） | `` |
| `tree-sitter-batch sha256=01a3b1b7a1dd210ff05c42324ab95a29294a4a7a38ac848498ad5727fa702054 url=https://codeload.github.com/wharflab/tree-sitter-batch/tar.gz/refs/tags/v0.11.1` | `` | MISSING | 允许（宽松协议） | `` |
| `tree-sitter-python sha256=4609a3665a620e117acf795ff01b9e965880f81745f287a16336f4ca86cf270c url=https://codeload.github.com/tree-sitter/tree-sitter-python/tar.gz/refs/tags/v0.25.0` | `` | MISSING | 允许（宽松协议） | `` |
| `tree-sitter-go sha256=2dc241b97872c53195e01b86542b411a3c1a6201d9c946c78d5c60c063bba1ef url=https://codeload.github.com/tree-sitter/tree-sitter-go/tar.gz/refs/tags/v0.25.0` | `` | MISSING | 允许（宽松协议） | `` |
| `tree-sitter-c-sharp sha256=207d4fa4132dcb4503ba9efce808d3c42d60126910ef092a68eb41291fc1c9b2 url=https://codeload.github.com/tree-sitter/tree-sitter-c-sharp/tar.gz/refs/tags/v0.24.0` | `` | MISSING | 允许（宽松协议） | `` |
| `tree-sitter-bash sha256=2e785a761225b6c433410ef9c7b63cfb0a4e83a35a19e0f2aec140b42c06b52d url=https://codeload.github.com/tree-sitter/tree-sitter-bash/tar.gz/refs/tags/v0.25.1` | `` | MISSING | 允许（宽松协议） | `` |
| `tree-sitter-rust sha256=061e90a539a55a6aa65dceb0ad6425c50ab1a6e3e6d4ba430e2795ed4550f10e url=https://codeload.github.com/tree-sitter/tree-sitter-rust/tar.gz/refs/tags/v0.24.2` | `` | MISSING | 允许（宽松协议） | `` |
| `tree-sitter-javascript sha256=9712fc283d3dc01d996d20b6392143445d05867a7aad76fdd723824468428b86 url=https://codeload.github.com/tree-sitter/tree-sitter-javascript/tar.gz/refs/tags/v0.25.0` | `` | MISSING | 允许（宽松协议） | `` |
| `tree-sitter-typescript sha256=2c4ce711ae8d1218a3b2f899189298159d672870b5b34dff5d937bed2f3e8983 url=https://codeload.github.com/tree-sitter/tree-sitter-typescript/tar.gz/refs/tags/v0.23.2` | `` | MISSING | 允许（宽松协议） | `` |
| `tree-sitter-yaml sha256=aeaff5731bb8b66c7054c8aed33cd5edea5f4cd2ac71654f3f6c2ba2073d8fac url=https://codeload.github.com/tree-sitter-grammars/tree-sitter-yaml/tar.gz/refs/tags/v0.7.2` | `` | MISSING | 允许（宽松协议） | `` |
| `tree-sitter-toml sha256=7d52a7d4884f307aabc872867c69084d94456d8afcdc63b0a73031a8b29036dc url=https://codeload.github.com/tree-sitter-grammars/tree-sitter-toml/tar.gz/refs/tags/v0.7.0` | `` | MISSING | 允许（宽松协议） | `` |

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
tree-sitter-python sha256=4609a3665a620e117acf795ff01b9e965880f81745f287a16336f4ca86cf270c url=https://codeload.github.com/tree-sitter/tree-sitter-python/tar.gz/refs/tags/v0.25.0
tree-sitter-go sha256=2dc241b97872c53195e01b86542b411a3c1a6201d9c946c78d5c60c063bba1ef url=https://codeload.github.com/tree-sitter/tree-sitter-go/tar.gz/refs/tags/v0.25.0
tree-sitter-c-sharp sha256=207d4fa4132dcb4503ba9efce808d3c42d60126910ef092a68eb41291fc1c9b2 url=https://codeload.github.com/tree-sitter/tree-sitter-c-sharp/tar.gz/refs/tags/v0.24.0
tree-sitter-bash sha256=2e785a761225b6c433410ef9c7b63cfb0a4e83a35a19e0f2aec140b42c06b52d url=https://codeload.github.com/tree-sitter/tree-sitter-bash/tar.gz/refs/tags/v0.25.1
tree-sitter-rust sha256=061e90a539a55a6aa65dceb0ad6425c50ab1a6e3e6d4ba430e2795ed4550f10e url=https://codeload.github.com/tree-sitter/tree-sitter-rust/tar.gz/refs/tags/v0.24.2
tree-sitter-javascript sha256=9712fc283d3dc01d996d20b6392143445d05867a7aad76fdd723824468428b86 url=https://codeload.github.com/tree-sitter/tree-sitter-javascript/tar.gz/refs/tags/v0.25.0
tree-sitter-typescript sha256=2c4ce711ae8d1218a3b2f899189298159d672870b5b34dff5d937bed2f3e8983 url=https://codeload.github.com/tree-sitter/tree-sitter-typescript/tar.gz/refs/tags/v0.23.2
tree-sitter-yaml sha256=aeaff5731bb8b66c7054c8aed33cd5edea5f4cd2ac71654f3f6c2ba2073d8fac url=https://codeload.github.com/tree-sitter-grammars/tree-sitter-yaml/tar.gz/refs/tags/v0.7.2
tree-sitter-toml sha256=7d52a7d4884f307aabc872867c69084d94456d8afcdc63b0a73031a8b29036dc url=https://codeload.github.com/tree-sitter-grammars/tree-sitter-toml/tar.gz/refs/tags/v0.7.0
```

## 2.1 构建期工具与系统 API（不随产品分发）

| 依赖 | 用途 | 许可证/来源 | 是否随包分发 |
|---|---|---|---|
| Python 3（≥3.8，仅标准库） | v1.4.0 构建期生成解析表压缩负载与指针补丁源码（`tools/gen_grammar_dump.py` / `tools/gen_grammar_tables.py`） | PSF-2.0（构建机自带） | 否 |
| Windows Compression API（`Cabinet.dll`，LZMS） | 运行期首次使用某语法时解压内嵌解析表；文档化系统 API（Windows 10 1809+） | Windows 系统组件 | 否（系统 DLL，非随包文件） |

> v1.4.0 未 vendor 任何压缩/解压实现：构建期 dumper 仅用同一系统 API，且写盘前解压回读校验。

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
