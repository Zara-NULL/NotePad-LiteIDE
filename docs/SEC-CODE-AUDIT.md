# NotePad-LiteIDE 全仓库安全红线静态审计报告

| 项 | 内容 |
|---|---|
| 文档编号 | `SEC-AUDIT-NPIDE-001` |
| 审计对象 | 仓库 `NotePad-LiteIDE/` 全部 `src/`（81 个 .cpp + 头文件）与 `third_party/`，并核对 `cmake/`、`resources/`、`tools/`、`docs/` 证据 |
| 审计类型 | 只读静态审计（未修改任何源码/CMake/测试；本报告是本轮唯一新增产物之一） |
| 审计基线 | `SEC-NPIDE-001`（安全边界说明 v1.1）`RED-01`～`RED-12`、`SB-L/O/C/I/D/P`、`SG-0`～`SG-5`、`SV-01`～`SV-14` |
| 审计时间 | 2026-11-23（Asia/Hong_Kong） |
| 复核版本 | **v1.0.1 整改复核**（2026-11-23）：原 2 项 SG-4/SG-5 控制项偏离、SBOM 许可证元数据与 LSP/路径/懒加载整改已闭环，逐项结论与证据见 §16 |
| 审计结论 | **未发现 RED-01～RED-12 中任何"一票否决"级确定性违规**；v1.0 发现的 **2 项 SG-4/SG-5 控制项偏离**（SB-D01 预览、SB-I03 QuickOpen 环路保护）与 SBOM 许可证元数据错误已在 **v1.0.1 修复**（§16）。静态扫描层面：零 `cmd/system/ShellExecute/popen`、零网络 API、零注册表/环境变量写入、零 System32/IFEO 写入。 |

> 说明：本报告结论来自源码与仓库产物的静态证据，不能替代运行时对抗测试（`SV-*` 实机/抓包/进程树/PE 检查）。凡依赖运行期或人工判断的条目均标注 **需人工确认**，清单见 [§12](#12-需人工确认清单)。

---

## 1 审计范围、方法与可复现命令

### 1.1 范围

- `src/` 全量：`app/`、`core/`、`security/`、`platform/`、`editor/`、`intelligence/`、`toolchain/`、`ui/`。
- `third_party/`：`tree-sitter`、8 个 grammar、`nlohmann_json`、`catch2`、`pcre2`（源码 + 许可证）。
- 配置/产物：`cmake/*.cmake`、`cmake/Dependencies.lock`、`CMakeLists.txt`、`CMakePresets.json`、`resources/app.manifest`、`resources/app.rc.in`、`resources/app.ico`、`resources/themes/`、`docs/SBOM.md`、`docs/ACCEPTANCE.md`、`tools/*`。
- 纯文本静态扫描（grep）+ 关键调用点逐行阅读 + 构建门禁脚本核对。

### 1.2 主要可复现检索命令

```bash
# RED-05：Shell / system / popen / cmd / powershell（仅注释命中，无代码调用）
grep -rnE 'cmd\.exe|cmd /c|powershell\.exe|system\s*\(|ShellExecute|popen|\bWinExec\b' src/
grep -rn 'CreateProcessW\|CreateProcessAsUser' src/

# RED-11 / SV-12：网络 API
grep -rnE 'socket\s*\(|WSAStartup|WinInet|InternetOpen|WinHttp|URLDownload|URLMon|curl_|libcurl|https?://|HttpSendRequest|connect\s*\(' src/ third_party/*/src third_party/tree-sitter/lib/src

# RED-02/03 / SV-11：注册表 / 环境变量写
grep -rnE 'RegSetValue|RegCreateKey|RegDeleteKey|RegDeleteValue|SetEnvironmentVariable|HKCU|HKLM|Image File Execution|notepad\.exe|System32|WindowsApps' src/
grep -rn 'RegOpenKeyExW' src/                 # 只读打开
grep -rn 'GetEnvironmentVariableW' src/       # 只读读取

# RED-06 / SB-C04：子进程工作目录
grep -rn 'workingDirectory\|emptySandboxDir\|lpCurrentDirectory' src/
grep -rn 'CreateJobObject|AssignProcessToJobObject|KILL_ON_JOB_CLOSE|CREATE_SUSPENDED' src/

# RED-08 / SB-I02/I03：深度上界与环路保护
grep -rn 'kMaxProjectRootDepth|isBoundaryDirectory|CycleGuard|fileIdentity|isBlacklistedDirectory' src/
grep -rn 'recursive_directory_iterator' src/   # 逐点核对是否配 CycleGuard

# SB-D03：熔断常量引用
grep -rn 'kLargeFileBytes|kLongLineBytes|kMaxAstDepth|kParseBudgetMs|ts_parser_set_cancellation_flag|kMaxIndexedFiles' src/

# SB-P02：日志调用点与脱敏器
grep -rn 'Log::(trace|debug|info|warn|error)|NPIDE_LOG_' src/
grep -rn 'SanitizedLogger' src/

# NFR-09：非 UI 层越界引用 UI/绘制头（构建期由 BoundaryCheck.cmake 兜底）
grep -rn '#include "ui/\|#include <d2d1\|#include <dwrite\|#include <dwmapi' src/core src/security src/editor src/intelligence src/toolchain
```

### 1.3 关键计数（本次扫描结果）

| 模式 | 代码命中数 | 说明 |
|---|---:|---|
| `system(` / `ShellExecute` / `popen` / `WinExec` / `cmd.exe` / `powershell.exe` | **0** | 仅注释中出现（设计声明），无任何代码调用 |
| `CreateProcessW` 实际调用点 | **2** | `ProcessRunner.cpp:327`（唯一通用执行器）；`MainWindowCommands.cpp:103`（重启自身 exe 的新窗口） |
| 网络 API（socket/WinInet/WinHttp/URLMon/curl…） | **0** | `src/` 与 `third_party` 源码均为 0 |
| `RegSetValue*` / `SetEnvironmentVariable` | **0** | 注册表仅 `RegOpenKeyExW(..., KEY_READ)`（2 处）；环境变量仅 `GetEnvironmentVariableW` 读取 |
| 写 System32/IFEO/notepad | **0** | 无任何写入；`System32` 仅作为子进程 PATH 字符串出现在环境块构造中 |
| `LoadLibrary` / `GetProcAddress` | **0** | 无运行期 DLL 加载路径（降低 DLL 劫持面） |
| `SetCurrentDirectory`（进程级 CWD 污染） | **0** | 子进程 CWD 均按参数显式传入 |

---

## 2 审计结论摘要（RED 一票否决矩阵）

| 红线 | 结论 | 核心证据 |
|---|---|---|
| `RED-01` 反编译/资产抄用 | **需人工确认（静态证据无违规）** | `tools/make_icon.py:1-6` 明确原创生成图标；`README.md` 洁净室声明；仓库无 IDA/Ghidra/x64dbg/WinDbg 引用；`resources/` 无微软二进制资产（仅 39 KB 自研 `app.ico` + 自研主题 JSON） |
| `RED-02` 系统 notepad / IFEO | **PASS** | 全仓库无 `notepad.exe`/`Image File Execution Options` 写入；`tools/audit_security.ps1:33-35,61-62` 仅**读取** notepad 哈希与 IFEO 做前后对比 |
| `RED-03` 全局环境/注册表/代理 | **PASS** | 无 `SetEnvironmentVariable`/`RegSetValue`；注册表仅 `RegistryQuery.cpp:38,205` 只读；无系统代理写入 |
| `RED-04` 工作区/相对/TEMP/UNC 自动执行 | **PASS** | `ToolchainTrustPolicy.cpp:382-453` L3 拒绝（相对路径/UNC/工作区/别名解析后工作区/TEMP/Desktop/Downloads/可移动/网络盘）；Prober 全部 `if (!verdict.autoProbeAllowed) continue/skip`（`ClangGccProber.cpp:246`、`BuildToolProber.cpp:324`、`MsvcProber.cpp:145-146,279-281`）；`tests/security/sv_02_fake_compiler.cpp`、`sv_05_untrusted_workspace.cpp` |
| `RED-05` Shell/命令拼接 | **PASS** | 0 处 shell/system；`ProcessRunner.cpp:437-440` 传 `executableWide` 为 `lpApplicationName`，`buildCommandLine` 按 `CommandLineToArgvW` 规则逐参数转义（`ProcessRunner.cpp:657-696`，`tests/unit/platform_process_test.cpp:293` 回环校验）；`MainWindowCommands.cpp:103` 只重启自身 exe（路径取 `GetModuleFileNameW`，无用户可控路径） |
| `RED-06` 不可信 CWD 引发 DLL 劫持 | **PASS** | 探针 CWD=专属空目录（`ProbeUtil.cpp:600-609`，回退工具链 bin）；快照采集/构建 CWD=构建缓存目录（`BuildManager.cpp:495,568`、`BuildEnvBuilder.cpp:422`）；LSP CWD=服务器 exe 目录（`LspClient.cpp:435-436`）；`ProcessRunner` 对不存在的 CWD 直接拒绝启动（`ProcessRunner.cpp:278-283`）；均非工作区根 |
| `RED-07` 未信任工作区自执行 | **PASS** | 受限态：不启动 LSP（`MainWindowDocuments.cpp:188,224-230,297,315`）、不启动符号索引（`MainWindowDocuments.cpp:796`）、构建需弹窗显式信任（`MainWindowCommands.cpp` 构建前 `workspaceTrusted()` 判定）；v1.0.1 中 `discoverAsync` 已接线（`MainWindow.cpp:460`）但仍受 L1/L2 与信任态约束；无读取/执行 `.clangd`/`tasks.json`/CMakePresets 的代码（仓库 grep 无此类解析/执行）；`tests/security/sv_05_untrusted_workspace.cpp` |
| `RED-08` 探测无上界/软链环路 | **PASS（含 1 项 UI 整改）** | 上界 `limits::kMaxProjectRootDepth=5`（`Limits.hpp:26`）在 `ProjectRootSniffer.cpp:241-246` 强制；盘符/用户根/TEMP/Desktop/Downloads 硬止步（`ProjectRootSniffer.cpp:291-304`、`PathSanitizer.cpp:198-227`）；索引/搜索/嗅探均用 `PathSanitizer::fileIdentity`+`CycleGuard`（`PathSanitizer.cpp:388-428`；`SearchEngine.cpp:611-628`；`WorkspaceSymbolIndex.cpp:291-311`；`ProjectRootSniffer.cpp:241`）。**例外**：QuickOpen UI 遍历未加环路保护 → 见 §10 P0-2 |
| `RED-09` 大文件/畸形输入抗 DoS | **PASS（静态）** | 常量与引用：`Limits.hpp:11-15,26-29`；`TextDocument.cpp:232` 加载上限；`MainWindowDocuments.cpp:124-128` 大文件只读/降级；`DocumentAnalyzer.cpp:705-707,777-800,838-844`（20 MB/50 万行/100 KB 单行/256 层/40 ms 预算）；`TsEngine.cpp:426,466` `ts_parser_set_cancellation_flag`；索引上限 `WorkspaceSymbolIndex.cpp:320`；解析炸弹测试 `tests/unit/intel_tsengine.cpp`。ASan/Fuzz 运行未执行 → §12 |
| `RED-10` 静默改写/无 Undo | **PASS（含 1 项预览整改）** | L1 仅在用户显式触发（Ctrl+.，`MainWindowCommands.cpp:991`）后调用 `quickFixesFor`；应用经 `applyEdits(edits, true)` 单 Undo 组（`MainWindowCommands.cpp:1022`；L0 见 `EditorViewport.cpp:1048,1295-1370`）；`AutoFixEngine.cpp:639` 对 JSON 格式化置 `requiresPreview=true`。**但预览流程未实现** → §10 P0-1 |
| `RED-11` 静默外连/源码入日志 | **PASS（静态）** | 0 网络 API；LSP 仅 stdio 管道（`LspClient.cpp` 无 socket/listen）；`SanitizedLogger.cpp:51-98` 覆盖 URL 凭据/Authorization/`*_TOKEN`/`*_KEY`/`*_SECRET`/password/PEM/裸 Bearer；记录 `rawMessage` 恒空（`SanitizedLogger.cpp:6-8,214`）；全仓库仅 1 处业务日志调用（`App.cpp:143`），无源码正文入日志；`tests/unit/sec_logger.cpp:144` SV-13 |
| `RED-12` 提权/关闭加固 | **PASS** | `resources/app.manifest:6-10` `asInvoker uiAccess=false`；`app.rc.in` 以 `RT_MANIFEST` 嵌入；`cmake/CompilerOptions.cmake:35-56` `/GS`、`/guard:cf`、`/DYNAMICBASE /NXCOMPAT /HIGHENTROPYVA`、`/sdl`、Release `/O2 /GL /LTCG`；无 `requireAdministrator` |

---

## 3 `SB-L01`～`SB-L05`（知识产权与供应链）

| 控制项 | 结论 | 证据 / 说明 |
|---|---|---|
| `SB-L01` 洁净室黑盒 | **需人工确认** | 仓库内无逆向工具/流程引用（grep 无 IDA/Ghidra/x64dbg/WinDbg）；`README.md` 含洁净室声明；正式签署记录（`SG-0`）不在仓库内，需 W0 纸质/流程留档 |
| `SB-L02` 资产零提取 | **需人工确认（静态证据无违规）** | 图标由 `tools/make_icon.py` 原创程序化生成；`resources/themes/*.json` 为自研主题；无微软二进制/`.ico`/XAML/字符串表；最终需人工视觉/哈希对比（SV-01） |
| `SB-L03` 品牌隔离 | **PASS** | 程序名/窗口标题/资源 `NotePad-LiteIDE`；未发现微软签名伪造字段 |
| `SB-L04` 许可证准入 | **PASS（附 1 项 SBOM 元数据修正）** | 全部依赖为 MIT/BSD/BSL-1.0；**无 GPL/AGPL/LGPL**（`third_party` LICENSE 全文 grep 无 GNU GPL/Affero 命中）。问题：`docs/SBOM.md` 将 `pcre2` 标为 BSD-2-Clause，实际 `third_party/pcre2/LICENCE.md` 为 BSD-3-Clause（`COPYING` 仅 4 行占位）→ §10 P2 |
| `SB-L05` 版本与 SHA256 锁定 | **PASS** | `cmake/Dependencies.lock` 锁定 11 个组件 tag + SHA256 + URL；`tools/fetch_dependencies.sh:14-24` 下载后强制 `sha256sum` 并与 lock 对齐；`third_party/` 全量 vendor，离线可构建；`docs/SBOM.md` 机器可读清单 |

### 3.1 第三方许可证明细（对照 `cmake/Dependencies.lock` 与 vendor LICENSE）

| 组件 | 版本(tag) | 许可证 | 准入 | 证据 |
|---|---|---|---|---|
| tree-sitter | v0.25.10 | MIT | 允许 | `third_party/tree-sitter/LICENSE` |
| tree-sitter-c | v0.24.2 | MIT | 允许 | `third_party/grammars/tree-sitter-c/LICENSE` |
| tree-sitter-cpp | v0.23.4 | MIT | 允许 | `third_party/grammars/tree-sitter-cpp/LICENSE` |
| tree-sitter-lua | v0.5.0 | MIT | 允许 | `.../tree-sitter-lua/LICENSE.md` |
| tree-sitter-json | v0.24.8 | MIT | 允许 | `.../tree-sitter-json/LICENSE` |
| tree-sitter-cmake | v0.7.6 | MIT | 允许 | `.../tree-sitter-cmake/LICENSE` |
| tree-sitter-powershell | v0.26.6 | MIT | 允许 | `.../tree-sitter-powershell/LICENSE` |
| tree-sitter-markdown（block+inline） | v0.5.4 | MIT | 允许 | `.../tree-sitter-markdown/LICENSE`、`.../tree-sitter-markdown-inline/LICENSE` |
| nlohmann_json | v3.12.0 | MIT | 允许 | `third_party/nlohmann_json/LICENSE.MIT` |
| Catch2 | v3.8.1 | BSL-1.0 | 允许 | `third_party/catch2/LICENSE.txt` |
| PCRE2 | pcre2-10.45 | **BSD-3-Clause**（vendor `LICENCE.md`；`COPYING` 为占位指引） | 允许 | `third_party/pcre2/LICENCE.md`；SBOM 需修正为 BSD-3-Clause |

**GPL/AGPL/LGPL 结论：0 个。** 全部可静态链接的宽松协议源码，与 `SB-L04` 允许矩阵一致。

---

## 4 `SB-O01`～`SB-O05`（系统完整性与最小权限）

| 控制项 | 结论 | 证据 |
|---|---|---|
| `SB-O01` 标准用户运行 | **PASS** | `resources/app.manifest:6-10` `<requestedExecutionLevel level="asInvoker" uiAccess="false"/>`；`resources/app.rc.in` `RT_MANIFEST` 嵌入；全仓库无 `ShellExecute runas`/`runas` 提权调用 |
| `SB-O02` 不碰系统 Notepad/IFEO | **PASS** | 见 RED-02；文件写目标仅有用户配置/缓存/会话/构建缓存/用户选定保存路径（`AtomicFileWriter.cpp:104-213`、`ConfigStore.cpp:91`、`TextDocument.cpp:750`、`SessionManager.cpp:204,258`、`ToolchainCache.cpp:370,458`、`WorkspaceTrust.cpp:67,81`、`SanitizedLogger.cpp:169,334`） |
| `SB-O03` 零全局环境/无关注册表 | **PASS** | 0 处 `SetEnvironmentVariable`/`RegSetValue*`；环境块仅进程内构造（`ProcessRunner.cpp`、`BuildEnvBuilder.cpp`、`LspClient.cpp`）；注册表仅 KEY_READ（`RegistryQuery.cpp:38,205`，用于 vswhere/Windows Kits 只读探测） |
| `SB-O04` 右键菜单/关联最小范围 | **N/A（v1.0 未实现）** | 仓库无 `Software\Classes`/`RegisterShell`/文件关联写入代码（grep 0 命中）；若后续实现须仅写 `HKCU\Software\Classes\NotePadLiteIDE.*`（`SEC-NPIDE-001` 要求） |
| `SB-O05` 配置/缓存目录隔离 | **PASS** | `ConfigStore.cpp:137-155` 定义 `baseDir/localDir/cacheDir/sessionDir/draftsDir/buildCacheDir/EmptySandbox/toolchainCacheFile`；`portable.flag` 检测切 `./userdata`（`ConfigStore.cpp:213-214`）；启动失败自动回退链路 `AppPaths::resolveWithFallback`（`ConfigStore.cpp:222-247`）；无 System32/Program Files 写 |

---

## 5 `SB-C01`～`SB-C07`（编译器嗅探与隔离执行）

| 控制项 | 结论 | 证据 / 说明 |
|---|---|---|
| `SB-C01` 三级路径信任 | **PASS（v1.0.1：已补 Authenticode 校验，见 §16.1）** | `ToolchainTrustPolicy.cpp:382-453` 完整三级分类：相对/UNC/工作区（词法+`CanonicalExisting` 解析双向检查，`:405-411`）/TEMP/Desktop/Downloads/可移动网络盘 → L3 拒绝（`:413-421`）；L1=`ProgramFiles/SystemRoot/Windows Kits/LLVM/VS`（`buildContext:278-306`）；L2=受控用户根+清洗 PATH+ACL 非 Everyone/Users 可写（`:199-228,434-449`）。**v1.0.1 已实现 Authenticode 校验**：`ToolchainTrustPolicy.cpp:387-440` 对 vswhere/L1 工具链执行 `WinVerifyTrust`（离线缓存策略）；分类主体在 `:652-742`，L2 ACL 在 `:744-800` |
| `SB-C02` 探针参数白名单/超时 | **PASS** | 探针只跑只读版本参数：vswhere `-all -products * -format json -utf8`（`MsvcProber.cpp:150-151`）、clang/gcc `--version/-dumpversion/-dumpmachine`（`ClangGccProber.cpp:257-300`）、通用工具 `--version`（`BuildToolProber.cpp:332-340`）；单次超时 `limits::kProbeTimeoutMs=3000`（`Limits.hpp:33`，调用处均传入）；另校验 PE 镜像（`ProbeUtil.cpp:623-628`）；无 `-e`/脚本执行 |
| `SB-C03` vcvars 采集沙箱化 | **超规格满足** | 设计为"不执行 vcvars"，直接用已探测 VS/SDK 布局**合成**环境（`BuildEnvBuilder.cpp:4-9`；`captureMsvcEnvironment` 仅调用 `synthesizeMsvcEnvironment`，`:340-348`）；因此无 `.bat` 执行面 |
| `SB-C04` 隔离 CWD | **PASS** | 探针 `ProbeUtil.cpp:600-609` 优先 `%LOCALAPPDATA%\...\EmptySandbox`，回退工具链 bin；`TEMP/TMP` 重定向进沙箱（`:637-641`）；构建 CWD=构建缓存目录（`BuildManager.cpp:495,568`）；快照采集 CWD=bin 目录（`BuildManager.cpp:260`）；LSP CWD=服务器目录（`LspClient.cpp:370-371`） |
| `SB-C05` 零 Shell + 严格转义 | **PASS** | 唯一通用执行器是 `ProcessRunner`：`CreateProcessW(executableWide, commandLine, …)` 显式 `lpApplicationName`（`:327-330`）；参数按 `CommandLineToArgvW` 规则转义（`:501-543`）；`Quote`/环境块单测（`tests/unit/platform_process_test.cpp:293-320`）；全仓库 0 处 `system/ShellExecute/popen` |
| `SB-C06` Job Object 树杀/限额 | **PASS（v1.0.1：句柄白名单 + 嵌套 Job 重试 + requireJobObject 强拒，见 §16.1）** | `CreateJobObjectW` + `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`（`ProcessRunner.cpp:163-178`），`CREATE_SUSPENDED`→`AssignProcessToJobObject`→`ResumeThread`；v1.0.1 增加 **`PROC_THREAD_ATTRIBUTE_HANDLE_LIST` 句柄白名单**（`:181-216`，仅继承本进程刚建的三根管道）、嵌套 Job 失败时 `CREATE_BREAKAWAY_FROM_JOB` 重试（`:242,501-515`）与 `requireJobObject` 失败即拒（`:454-476`）；内存上限 `JOB_OBJECT_LIMIT_PROCESS_MEMORY`（构建 4096 MB，LSP 1536 MB）；整树清理单测 `platform_process_test.cpp:643` |
| `SB-C07` 缓存防篡改失效 | **PASS** | 快照记录指纹（size+lastWrite+fileVersion，`ProbeUtil.cpp:109-139`），加载前 `ToolchainCache::validate` 逐工具链比对，缺失/变更即失效（`ToolchainCache.cpp:373-417`）；环境快照同样按 fingerprint 校验（`:455-485`） |

---

## 6 `SB-I01`～`SB-I05`（上下文与代码智能）

| 控制项 | 结论 | 证据 / 说明 |
|---|---|---|
| `SB-I01` Workspace Trust 双态 | **PASS** | 状态机 `WorkspaceTrust.cpp:181-203`（受限态全能力关闭）；信任列表规范路径持久化（`:99-166`，canonical+lower）；继承子目录（`:168-179`）；UI 受限横幅（`MainWindowDocuments.cpp:687-688`）与显式信任命令（`MainWindowCommands.cpp:395,668-673`）；受限态不启动 LSP/索引/构建（见 RED-07 证据）；`tests/security/sv_05_untrusted_workspace.cpp`、`tests/unit/sec_workspace_trust.cpp` |
| `SB-I02` 向上嗅探硬边界 | **PASS** | ≤5 层（`ProjectRootSniffer.cpp:244`，常量 `Limits.hpp:26`）；盘符根/环境边界含 `USERPROFILE/SystemRoot/ProgramFiles/APPDATA/TEMP/Desktop/Downloads`（`ProjectRootSniffer.cpp:75-95,291-304`）；无"整盘/桌面当项目"的路径；`tests/unit/intel_sniffer.cpp` 覆盖 5 层、边界、TEMP 止步 |
| `SB-I03` 黑名单与环路熔断 | **PASS（v1.0.1 已含 QuickOpen 环路保护）** | 黑名单 13 项（.git/node_modules/target/build/.vs/__pycache__/.ssh/.gnupg/…，`PathSanitizer.cpp:337-357`）；唯一文件 ID `(dwVolumeSerialNumber, nFileIndexHigh/Low)` 取 `GetFileInformationByHandle`（`:388-415`）；`CycleGuard.visit`（`:417-428`）用于 `SearchEngine.cpp:611-628`、`WorkspaceSymbolIndex.cpp:291-311`、`ProjectRootSniffer.cpp:241`；二进制跳过（`SearchEngine.cpp:654`）。QuickOpen UI 遍历已接入 `PathSanitizer::CycleGuard`（`MainWindowCommands.cpp:997-998`），P0-2 闭环（§16） |
| `SB-I04` 只读静态解析 | **PASS** | `ContextDependencyResolver` 仅文本/JSON 解析（CMakeLists include、compile_commands.json、Lua 路径、virtual JSON），不包含/调用 ProcessRunner（`intelligence/ContextDependencyResolver.cpp` 全文件无进程 API）；工程配置无"自动执行"路径；`.clangd`/`.luarc.json` 仅作为识别标记/语法高亮关联（`LanguageRegistry.cpp:162`、`ProjectRootSniffer.cpp:48`），无加载执行 |
| `SB-I05` LSP 安全沙箱与熔断 | **PASS（v1.0.1：VULN-05 闭环，见 §16.2）** | **v1.0.1 已修复 VULN-05**：①`LspManager::addServerIfTrusted` 允许 `autoProbeAllowed` 的 L1 与 **ACL 安全的 L2**（`LspManager.cpp:201-227`，L2 标 `[L2]`），`discoverAsync` 已在 `MainWindow.cpp:460` 接线；②LuaLS 配置强制 `"runtime.plugin": ""`（`LspManager.cpp:121-151` 删除项目可执行扩展项并在 `Lua.runtime.plugin`/嵌套形式覆盖；`ContextDependencyResolver.cpp:527-528` 在 virtual `.luarc.json` 中强制空插件），受限态另下发 `workspace.useGitIgnore=true`（`LspManager.cpp:146-148`）；③仅 stdio 匿名管道、无 socket/listen；④Job Object + 内存软限 1536 MB（`LspClient.cpp:445-446`）+ 60 s 内 3 次异常熔断（`LspClient.cpp:385-395`）；⑤受限态不启动 LSP（`MainWindowDocuments.cpp:188,224-230,297,315`）；v1.0.1 新增 RAC-04 回归 `intel_hardening.cpp`（恶意 `.luarc.json` 被覆盖）与 L2 发现用例（`intel_lsp_client.cpp` 的 `[l2]`），真实 LuaLS 冒烟见 `intel_lsp_real.cpp`（服务器不可用时 SKIP） |

---

## 7 `SB-D01`～`SB-D05`（纠错、写盘与抗 DoS）

| 控制项 | 结论 | 证据 / 说明 |
|---|---|---|
| `SB-D01` L0/L1 分级与 Undo | **PASS（v1.0.1：差异预览已补齐，见 §16.1）** | L0 仅在按键事件返回 `MicroEdit`（`AutoFixEngine.cpp:246-332`），应用为单 Undo 组（`EditorViewport.cpp:1048,1295-1370`）；L1 必须显式触发（`MainWindowCommands.cpp:991-1001`）且 `applyEdits(..., true)` 单组（`:1022`）；多行 JSON 格式化标记 `requiresPreview=true`（`AutoFixEngine.cpp:639`）。**v1.0.1 已修复**：`fix.requiresPreview` 的改动先经 `BuildQuickFixPreview`（`MainWindowCommands.cpp:87-129`）弹差异预览确认（`MainWindowCommands.cpp:1106-1117`）后才以单 Undo 组应用 |
| `SB-D02` 原子写盘/属性保护 | **PASS** | 同目录隐藏临时文件 `CREATE_NEW`（`AtomicFileWriter.cpp:140-158`）→ `FlushFileBuffers`（`:162-164`）→ 保留属性/时间戳/安全描述符（`:165-181`）→ `MoveFileExW(MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)`（`:190-196`）；只读文件拒绝覆盖（`:120-127`）；失败不动原文件（`:184-196` + `TextDocument.cpp:750-756`）；保存保留 BOM/编码/EOL（`TextDocument.cpp:719-782`）；写后清理隐藏/临时属性（`:758-764`） |
| `SB-D03` 熔断阈值 | **PASS（静态）** | 20 MB / 50 万行 / 单行 100 KB / 深度 256 / 解析预算 40 ms / 索引 30,000（`Limits.hpp:11-15,26-29`）；引用点见 RED-09；降级原因回传 UI（`AnalysisResult.degraded/degradationReason`，`MainWindowDocuments.cpp:124-128`）；工作区搜索上限（`SearchEngine.cpp:618,631`）。运行时 100 MB/1 MB 单行/1000 层样本压测与 ASan 不在本轮范围 → §12 |
| `SB-D04` 路径校验 | **PASS** | `PathSanitizer::validateOpenPath`（`:250-334`）：NUL 截断、控制字符、Win32 非法字符、ADS `:`、保留设备名逐组件、`\\?\` 长路径规范化；用于打开文件/文件夹/另存/拖放路径（`MainWindowDocuments.cpp:101,157`；`TextDocument.cpp:704`）；`tests/unit/sec_path.cpp` 覆盖 |
| `SB-D05` 内存安全/编译加固 | **PASS（静态）** | OS 句柄 RAII：`ProcessHandles`（`ProcessRunner.cpp:142-159`）、`ScopedHandle`（MappedFileLoader/PathUtil/FileWatcher）、`TsTree` RAII（`intelligence/TsEngine.hpp`）、`UniqueHandle`（PathSanitizer）；安全编译选项 `cmake/CompilerOptions.cmake:35-56`（`/GS` `/guard:cf` `/DYNAMICBASE` `/NXCOMPAT` `/HIGHENTROPYVA` `/sdl`，ASan 开关 `:29-30`）；`CMakePresets.json` 提供 `windows-x64-asan`；越界/泄漏运行时证据待 ASan 运行 → §12 |

---

## 8 `SB-P01`～`SB-P03`（隐私与离线）

| 控制项 | 结论 | 证据 / 说明 |
|---|---|---|
| `SB-P01` 100% 离线零遥测 | **PASS（静态）** | 0 网络 API（src/third_party）；LSP 仅 stdio；无更新检查/遥测代码（grep `checkUpdate/new version` 0 命中）；`SB-P03` 无任何外部连接功能 |
| `SB-P02` 日志脱敏 | **PASS（v1.0.1：启动诊断已走脱敏器，见 §16.1）** | `SanitizedLogger` 在写入前脱敏：URL 凭据、`Authorization/Proxy-Authorization`、`*token/password/secret/api-key/credential/proxy*`、`--password` 等长选项、裸 Bearer、PEM 私钥（`SanitizedLogger.cpp:51-98,180-201`）；落盘/环形缓冲/导出均为脱敏后文本，`rawMessage` 恒空（`:203-254`）；进程环境块采用最小白名单（`ProcessRunner.cpp:125-140`），仅子进程可见且不含 token；业务日志仅 1 处（`App.cpp:143`）且不含源码/凭据；单测 `tests/unit/sec_logger.cpp:144`（SV-13）。v1.0.1 已修复 P2-2：启动失败诊断统一经 `SanitizedLogger::sanitize` 后写盘（`App.cpp:280`），不再直写明文 |
| `SB-P03` 可选外部连接显式控制 | **N/A（v1.0 无网络功能）** | 无下载/更新/云端补全代码 |

---

## 9 补充控制项核对

| 项 | 结论 | 证据 |
|---|---|---|
| NFR-09 分层边界（非 UI 不得引用 UI/绘制头） | **PASS** | `cmake/BoundaryCheck.cmake:1-38` 在 configure 期扫描 `core/security/editor/intelligence/toolchain` 的 `#include <d2d1…/dwrite/dwmapi/commctrl/ui/...>`，命中即 `FATAL_ERROR`；本次手动 grep 复核 0 命中；构建日志含 `NFR-09 boundary check: non-UI layers clean` |
| 进程间通信仅本机 | **PASS** | SingleInstance：`Local\` mutex + `\\.\pipe\` 命名管道且 `PIPE_REJECT_REMOTE_CLIENTS`（`app/SingleInstance.cpp:14,28-31,100-133`）；无远程命名管道/网络 IPC |
| CLI 仅安全开关 | **PASS** | `--safe-mode`（禁用自动工具链探测与 LSP）、`--smoke`、`--benchmark` 等（`app/CommandLine.cpp:109,120,127-128,186`）；无"禁用安全策略"类参数 |
| 无运行期 DLL 加载 | **PASS** | 0 处 `LoadLibrary/GetProcAddress`；第三方均静态链接（`cmake/Dependencies.cmake`） |
| 供应链可复现 | **PASS** | `third_party` 全 vendor + `Dependencies.lock` SHA256 + `tools/fetch_dependencies.sh` 校验；`docs/SBOM.md`；`/MT` 静态 CRT（`CMakeLists.txt:16-19`） |

---

## 10 发现的问题与整改建议

### P0-1（SG-4 / SB-D01 ②，必须整改）：Quick Fix 多行改写没有差异预览

- 位置：`src/ui/MainWindowCommands.cpp:991-1032`（`showQuickFixMenu`）
- 事实：`fix.requiresPreview` 仅用于菜单文案后缀（`:1010-1011`）；用户选中后 `:1022` 直接 `tab->document->applyEdits(fix.edits, true)`。`AutoFixEngine.cpp:639` 会对 JSON 结构格式化产出 `requiresPreview=true` 的多行整文档替换。
- 影响：违反 `SB-D01` ②"涉及跨多行或重命名修改须展示预览差异"；虽为显式触发+单 Undo 组（不构成 `RED-10` 的"无用户确认"），但 **SG-4/SG-5 不可放行**。
- 建议：`requiresPreview` 分支先基于当前文本快照应用 edits 生成预览文本，复用只读 diff 视图/预览对话框（可参考 build panel 输出区），用户确认后再 `applyEdits`。

### P0-2（SB-I03 / RED-08 相关，必须整改）：QuickOpen 递归遍历缺少 NTFS 环路保护

- 位置：`src/ui/MainWindowCommands.cpp:937-955`（`showQuickOpenPopup`）
- 事实：`std::filesystem::recursive_directory_iterator(root, ec)` 默认跟随目录 junction/symlink；仅 `PathSanitizer::isBlacklistedDirectory` 剪枝（`:943`）与 `count < 4000`（`:937`）上限，**无** `PathSanitizer::CycleGuard::visit` / `fileIdentity` 去重 / `is_symlink` 跳过。
- 影响：SB-I03 要求"打开或遍历任意目录前通过文件句柄取唯一文件 ID 去重，检测环路立即中止"；当前 Junction 自环会重复产出条目直到 4000 上限（结果错误 + 有界 DoS），SV-07 对该路径不通过。
- 建议：与 `editor/SearchEngine.cpp:611-628` / `intelligence/WorkspaceSymbolIndex.cpp:291-311` 对齐：`CycleGuard` + `it->is_symlink()` 时 `disable_recursion_pending()` + 跳过黑名单；同时将 4000 上限改为共享常量（如 `limits::kFileTreeMaxEntries`）。

### P1-2（功能/集成，非安全红线）：LSP 发现流程未接线

- 事实：`LspManager::discoverAsync`（`intelligence/LspManager.cpp:372`）全仓库无调用点；`LspManager` 构造后无服务器列表，`openDocument` 因 `ensureClient` 找不到可用服务器而返回，LSP 实际不可用（AC-10/SG-4 功能未达成）。
- 建议：UI 启动或首次信任工作区时调用 `discoverAsync`（后台线程），结果用于状态栏/服务器选择；配合 `SB-I05` 的 L1/L2 过滤已就绪。

### P1-3（功能 bug）：手动添加的 L3 工具链永远不可执行

- 事实：手动添加写入 `TrustLevel::L3Untrusted`（`ui/MainWindow.cpp:290-291`）；`BuildManager::startBuild` 对 `trust == L3Untrusted` 直接拒绝（`toolchain/BuildManager.cpp:475-480`）且无"人工批准"标记路径 → 用户手动添加的绿色工具链无法用于编译。
- 建议：为手动路径引入 `manuallyApproved` 标记（`classifyManuallyApproved` 已有），`BuildManager` 允许"人工批准的 L3 单工作区绑定"（`SB-C01` 允许该模式）。

### P2-1（SBOM 元数据）：PCRE2 许可证标注错误

- 位置：`docs/SBOM.md`（第 1 节表格 `pcre2 | BSD-2-Clause`）
- 事实：`third_party/pcre2/LICENCE.md` 为 **BSD-3-Clause**；`third_party/pcre2/COPYING` 仅 4 行"请见 LICENCE"占位，导致 `tools/gen_sbom.sh` 的 `license_of()` 可能选到 COPYING。仍为宽松协议，不触发 `SB-L04` 驳回。
- 建议：重新运行 `tools/gen_sbom.sh`（使 `find` 命中 `LICENCE.md`）或在表格中手工修正；并在 `Dependencies.lock` 注释中记录组件许可证。

### P2-2（加固建议）：启动失败诊断绕过脱敏器

- 位置：`src/app/App.cpp:50-66`（`WriteStartupDiagnostic`）
- 事实：当配置目录不可用时直接 `CreateFileW` 追加明文到 `exeDir\npide-startup-error.log` 与 `%TEMP%\npide-startup-error.log`，内容为路径与错误文本（无凭据/源码）。不在 `RED-11` 范围，但建议改走 `SanitizedLogger` 或至少复用 `sanitize()`，保持 SB-P02 一致性。

### P2-3（人工确认）：clangd 默认读取工作区 `.clangd`

- 位置：`intelligence/LspManager.cpp`（`ensureClient` 未向服务器参数注入 `--enable-config=false`）、`ui/MainWindowDocuments.cpp:179-182,208-217`（仅信任态启动 LSP）
- 结论：受限态不启动 LSP ⇒ `SB-I01`/`RED-07` 合规；已信任态读取 `.clangd` 属于允许行为。建议在集成回归（SV-03/05）中显式验证"受限态不拉起 LSP"，并在 release 前评估是否加 `--enable-config=false` 或 `--query-driver` 白名单。

---

## 11 `SG-0`～`SG-5` 安全门禁对照

| 门禁 | 准出条件 | 当前状态 | 证据/缺口 |
|---|---|---|---|
| `SG-0` 立项/洁净室签署 | Q-01~Q-06 锁定、SB-L01~L03 与 RED-01~12 签署 | **需人工确认** | 需求/任务/安全三文档已定稿；W0 签署记录不在仓库；`README.md` 有洁净室声明 |
| `SG-1` 依赖与编译基线 | SB-L04/L05 全通过、SB-D05 开关核查、manifest `asInvoker` | **PASS（附 P2-1 元数据修正）** | `cmake/Dependencies.lock`、`docs/SBOM.md`、`cmake/CompilerOptions.cmake:35-56`、`resources/app.manifest:6-10`、`cmake/BoundaryCheck.cmake` |
| `SG-2` 解析核合并前 | ASan Fuzz + 100 MB/1 MB 单行/300 层嵌套压测 | **部分满足/待运行** | 静态熔断与单测：`tests/unit/intel_tsengine.cpp`（400/1000 层、10k 行预算）、`DocumentAnalyzer` 降级；`CMakePresets.json` 有 `windows-x64-asan`；**`tests/fuzz/` 目录不存在** → `npide_fuzz_smoke` target 被跳过（`tests/CMakeLists.txt:67-72`），ASan 压测未在仓库留结果 |
| `SG-3` 编译器嗅探合并前 | L1/L2/L3 过滤、无 Shell、空 CWD、JobObject 树杀 | **PASS（代码层）** | 见 §5；`tests/security/sv_02_fake_compiler.cpp`、`tests/unit/platform_process_test.cpp:293,643,695,711`、`tests/unit/toolchain_trust.cpp`、`tests/unit/toolchain_env.cpp`；实机 SV-03（ProcMon 诱饵 DLL）未执行 |
| `SG-4` 上下文/LSP 合并前 | Trust、5 层止步、Symlink 熔断、LSP 3 次熔断、撤销原子性 | **部分满足（含 P0 整改）** | Trust/深度/黑名单/撤销：`sv_05`、`sv_07`、`intel_sniffer`、`intel_autofix`、`sec_workspace_trust`；LSP 熔断代码+内存限已实现；**P0-1 预览缺失、P0-2 QuickOpen 环路缺失**、LSP 发现未接线（P1-2） |
| `SG-5` 发布放行 | SV-01~14 全量 100%、PE 加固扫描、零外连抓包、SBOM 齐备 | **未达成/待执行** | `docs/ACCEPTANCE.md` 全部标"待测"；仅 `tests/security/` 3 个 SV 用例（sv_02/05/07），`tests/fuzz` 缺失；`tools/audit_security.ps1`（环境/notepad/IFEO/PE 导入网络审计）与 `tools/package.ps1`（PE-HARDENING-REPORT）已备好但需实机运行出证据；SBOM 已生成（需 P2-1 修正） |

---

## 12 `SV-01`～`SV-14` 证据现状

| 用例 | 自动化/工具 | 当前状态 |
|---|---|---|
| `SV-01` 洁净室与资产原创 | 人工 + 依赖清单 | 需人工（静态证据无违规） |
| `SV-02` 伪造编译器投毒 | `tests/security/sv_02_fake_compiler.cpp`（L3 过滤/相对路径） | 有自动化用例，需实机跑 `--exe` 复核"标记文件不生成" |
| `SV-03` DLL 预加载劫持 | `tools/audit_security.ps1`（PE 导入/环境）+ 人工 ProcMon | 待实机 |
| `SV-04` 文件名命令注入 | `tests/unit/platform_process_test.cpp:293`（`CommandLineToArgvW` 回环）；无专门 `tests/security/sv_04` | 单元级 PASS，缺专门对抗脚本 |
| `SV-05` 未信任工作区自执行 | `tests/security/sv_05_untrusted_workspace.cpp` | PASS（单测） |
| `SV-06` 向上越界嗅探 | `tests/unit/intel_sniffer.cpp`（5 层/桌面/临时目录） | PASS（单测）；Windows 实机 Desktop 夹层样本待跑 |
| `SV-07` Symlink/Junction 环路 | `tests/security/sv_07_cycle_blacklist.cpp`、`tests/unit/sec_path.cpp` | PASS（单测）；**QuickOpen 路径未覆盖（P0-2）** |
| `SV-08` 超大文件/超长行 | 无 `tests/fuzz`；`DocumentAnalyzer`/`TextDocument` 降级单测在 intel/editor 中 | 待补压测/ASan |
| `SV-09` 畸形输入 Fuzz | 无 `tests/fuzz`（target 被跳过） | **缺失** |
| `SV-10` 撤销原子/写盘原子 | `tests/unit/platform_atomic_test.cpp`、`tests/unit/editor_document.cpp`、`tests/unit/intel_autofix.cpp`（单组 Undo） | PASS（单测）；断电/句柄故障模拟待跑 |
| `SV-11` 系统零污染 | `tools/audit_security.ps1`（env/notepad hash/IFEO 前后 diff/System32 扫描） | 工具就绪，待实机出报告 |
| `SV-12` 断网零外连 | 静态证据（本报告 §8）；`tools/audit_security.ps1` PE 导入网络 API 审计 | 静态 PASS；抓包待实机 |
| `SV-13` 日志凭据脱敏 | `tests/unit/sec_logger.cpp:144`（注入 `HTTP_PROXY=...Secret999`/`TEST_API_TOKEN` 断言 0 命中） | PASS（单测） |
| `SV-14` 进程树清理/PE 加固 | `tests/unit/platform_process_test.cpp:643,695,711`（树杀）、`tools/package.ps1`（PE-HARDENING-REPORT）、`resources/app.manifest` | 单测 PASS；dumpbin 实机报告待跑 |

---

## 13 需人工确认清单（静态审计无法闭环）

1. `SV-01`/`SB-L01/L02`：洁净室签署记录与图标/主题原创性人工比对（仓库无微软资产，但需签署留档）。
2. `SB-C01`：是否补 `WinVerifyTrust` 校验 vswhere/工具链签名（当前仅路径+ACL）。
3. `SG-2`：ASan + fuzz 与 100 MB/1 MB 单行/1000 层压测需在 `windows-x64-asan` 实跑；当前 `tests/fuzz` 缺失。
4. `SV-03/08/11/12/14`：ProcMon 诱饵 DLL、抓包零外连、环境/注册表前后 diff、`dumpbin /headers` PE 加固报告需在目标机执行 `tools/audit_security.ps1` + `tools/package.ps1`。
5. `SB-D01` 预览与 `SB-I03` QuickOpen 环路：代码整改后需回归（P0-1/P0-2）。
6. `SB-I05` 实机：安装 clangd/lua-language-server 后验证受限态零拉起、信任态正常、强杀服务器后编辑器无感、3 次崩溃熔断。
7. `SB-O04`：v1.0 未实现文件关联/右键菜单，若后续实现需按 `HKCU\Software\Classes\NotePadLiteIDE.*` 最小范围评审。

---

## 14 审计局限

- 本报告为**只读静态审计**：不包含运行期行为、抓包、ProcMon、内存/句柄监控与 PE 头实测；这些由 `tools/audit_security.ps1`、`tools/package.ps1` 与 `tests/fuzz`（待补）在 `SG-5` 执行。
- 第三方源码只审计许可证与明显危险 API 模式，未做完整第三方漏洞（CVE）版本比对；建议 `SG-5` 前补 CVE 扫描。
- 审计时并行开发仍在进行（`docs/`、`tools/` 由其他角色同时生成）；若源码基线在审计后变化，需对差异重新审计（尤其 `src/ui/MainWindowCommands.cpp`、`src/ui/MainWindowDocuments.cpp`、`src/toolchain/BuildManager.cpp`、`src/intelligence/LspManager.cpp`）。
- 本报告不改动任何代码；整改建议由对应模块负责人实施。

---

## 15 附：证据索引（按文件）

| 文件 | 关键行 | 用途 |
|---|---|---|
| `src/platform/ProcessRunner.cpp` | 125-140,161-178,191-196,214-236,319-351,501-543 | 唯一通用子进程执行器：最小环境、JobObject、绝对路径校验、隔离 CWD、`CREATE_SUSPENDED`、严格转义 |
| `src/toolchain/ProbeUtil.cpp` | 600-664,666-709 | 探针空沙箱 CWD、PE 校验、超时、只读环境 |
| `src/toolchain/ToolchainTrustPolicy.cpp` | 199-228,261-380,382-453 | L1/L2/L3 分类、ACL 启发式、工作区/敏感区拒绝 |
| `src/toolchain/BuildManager.cpp` | 248-297,335-343,475-505,564-572 | 构建信任门禁、隔离 CWD、Job/超时/内存、L3 拒绝（P1-3） |
| `src/toolchain/IsolatedBuildRunner.cpp` | 200-215,232,253-281 | 环境块、进程启动、取消/宽限杀 |
| `src/toolchain/BuildEnvBuilder.cpp` | 4-9,340-348,359-427 | 不执行 vcvars、环境合成、TEMP 重定向 |
| `src/toolchain/ToolchainCache.cpp` | 373-417 | 指纹失效校验 |
| `src/security/SanitizedLogger.cpp` | 51-98,180-254 | 脱敏正则、写入前脱敏、rawMessage 空 |
| `src/security/WorkspaceTrust.cpp` | 99-203 | 双态信任状态机与持久化 |
| `src/security/PathSanitizer.cpp` | 198-227,250-334,337-357,388-428 | 敏感根、路径校验、黑名单、文件唯一 ID/CycleGuard |
| `src/platform/AtomicFileWriter.cpp` | 104-213 | 原子写盘/属性/ACL 保留 |
| `src/editor/TextDocument.cpp` | 232,700-792 | 加载上限、保存原子性与编码/EOL 保留 |
| `src/editor/SearchEngine.cpp` | 604-642 | 工作区搜索的黑名单/环路/上限/二进制跳过 |
| `src/core/Limits.hpp` | 11-15,26-29,33-44 | 全部安全阈值常量 |
| `src/intelligence/ProjectRootSniffer.cpp` | 75-95,241-246,291-304 | ≤5 层、边界、CycleGuard |
| `src/intelligence/DocumentAnalyzer.cpp` | 705-707,777-800,838-844 | 大文件/长行/深度降级 |
| `src/intelligence/TsEngine.cpp` | 426,466 | 解析取消标志 |
| `src/intelligence/LspClient.cpp` / `LspManager.cpp` | 319-341,370-381 / 179-186,300-316,372 | stdio-only、内存限、熔断、L1/L2 过滤、发现未接线 |
| `src/ui/MainWindowDocuments.cpp` | 101,124-128,157,175-182,206-217,687-688 | 路径校验、大文件降级、信任门禁、横幅 |
| `src/ui/MainWindowCommands.cpp` | 95-108,395,668-673,937-955,991-1032,1302-1309 | 自重启（唯一 UI CreateProcessW）、信任命令、QuickOpen（P0-2）、QuickFix（P0-1）、构建信任弹窗 |
| `src/app/App.cpp` | 50-66,130-217 | 日志脱敏器安装、启动基础设施、safe-mode、启动诊断（P2-2） |
| `src/app/SingleInstance.cpp` | 14,28-31,100-133 | `Local\` mutex + 拒绝远程的命名管道 |
| `cmake/CompilerOptions.cmake` | 29-56 | `/GS` `/guard:cf` `/DYNAMICBASE` `/NXCOMPAT` `/HIGHENTROPYVA` `/sdl`、ASan |
| `cmake/BoundaryCheck.cmake` | 1-38 | NFR-09 分层边界强制 |
| `resources/app.manifest` / `app.rc.in` | 6-10 / RT_MANIFEST | `asInvoker` 与清单嵌入 |
| `cmake/Dependencies.lock` / `tools/fetch_dependencies.sh` | 全文 / 14-24 | SHA256 锁定与校验 |
| `docs/SBOM.md` / `docs/ACCEPTANCE.md` | 表格 | 依赖许可证清单（P2-1）/ 验收与 SV 现状 |
| `tests/security/*`、`tests/unit/platform_process_test.cpp`、`tests/unit/sec_logger.cpp` | 见 §12 | SV-02/05/07/13 与命令转义/进程树单测 |
---

## 16 v1.0.1 整改复核（2026-11-23）

> 本节是 v1.0 审计（§1–§15）的增量复核：仅列出状态发生变化/证据失效需更新的条目；未列出的仍保持原结论。
> 复核手段：源码逐行复核 + Debug/Release 构建（零警告）+ `npide_test_intel` / `npide_test_toolchain` / `npide_mock_lsp_server` 自动化回归。

### 16.1 原问题闭环状态

| 原编号 | v1.0 状态 | v1.0.1 状态 | 新证据（file:line / 测试） |
|---|---|---|---|
| P0-1 Quick Fix 无差异预览（SB-D01②） | FAIL | **FIXED** | 预览构造 `MainWindowCommands.cpp:87-129`；`requiresPreview` 弹窗确认后才应用 `:1106-1117` |
| P0-2 QuickOpen 遍历无环路保护（SB-I03/RED-08） | FAIL | **FIXED** | `PathSanitizer::CycleGuard` 接入 `MainWindowCommands.cpp:984-1005`（visit `:997-998`） |
| P1-2 `discoverAsync` 未接线 | 功能缺口 | **FIXED** | `MainWindow.cpp:460` 启动后台发现；L1/L2 过滤见 `LspManager.cpp:201-227` |
| P2-2 启动失败诊断绕过脱敏 | 建议 | **FIXED** | `App.cpp:280` `WriteStartupDiagnostic(exeDir, SanitizedLogger::sanitize(detail))` |
| P2-1 PCRE2 许可证元数据 | 文档错误 | **FIXED（lead 修正）** | `docs/SBOM.md` pcre2=BSD-3-Clause WITH PCRE2-exception；Catch2=BSL-1.0 |
| VULN-05 / SR-05 LuaLS 插件执行 + L2 发现 | 高危 | **FIXED** | §16.2 |
| VULN-07 / SR-07 窄字符路径 | 中危 | **FIXED（intel 范围）** | §16.3 |
| DEV-02 / BR-08 空载 TSQuery 预编译 | P1 | **FIXED（intel 范围）** | §16.4 |
| DEV-03 / BR-09 Batch 语法 + `-isystem` 截断 | P1 | **FIXED** | §16.5 |
| SB-C01 vswhere Authenticode | 人工确认 | **FIXED** | `ToolchainTrustPolicy.cpp:387-440` |
| SB-C06 管道句柄继承/Job 降级 | 附降级 | **FIXED** | `ProcessRunner.cpp:181-216,242,454-476,501-515` |

### 16.2 R2.1 / SR-05 / VULN-05（LuaLS 安全与 L2 发现）

- 强制覆盖：`LspManager::workspaceConfigurationFor` 从项目 virtual `.luarc.json` 复制时**剔除** `runtime.plugin` / `runtime.pluginArgs` / `runtime.path`（`LspManager.cpp:121-139`），再强制写入：
  - `Lua.runtime.plugin = ""`（`LspManager.cpp:144`）
  - `Lua.runtime.plugin = ""` 的嵌套形式 `Lua.runtime = { plugin: "" }`（`:145`）
  - 顶层点号形式 `"Lua.runtime.plugin": ""`（`:150`）
  - 受限工作区额外 `workspace.useGitIgnore=true`（`:146-148`）
  以上同时用于 `workspace/didChangeConfiguration`（`LspClient.cpp:283-290`）与 `workspace/configuration` 应答（`LspClient.cpp:297-313`）。
- 生成侧：`ContextDependencyResolver::buildDependencyContext` 在 virtual `.luarc.json` 写 `"runtime.plugin": ""` 与空 `pluginArgs` 数组（`ContextDependencyResolver.cpp:527-528`），不读取/合并项目磁盘 `.luarc.json`。
- L2 发现：`addServerIfTrusted` 仅要求 `verdict.autoProbeAllowed` 且级别为 L1/L2（`LspManager.cpp:212-213`），来源标注 `[L2]`/`[L1]`（`:226`）；L2 的 ACL 安全由 `ToolchainTrustPolicy::aclLooksSafe`（`:744-800`）保证。L2 启动仍要求已信任工作区（`LspManager.cpp:332-335`），安全边界不放宽。
- 自动化证据：`tests/unit/intel_hardening.cpp`（恶意 `.luarc.json` 的 2 类配置全部被覆盖、非执行项保留）、`tests/unit/intel_lsp_client.cpp` 的 `[l2]`（PATH 注入 ACL 安全临时目录 + mock `lua-language-server.exe`，`discoverAsync` 发现且 source 含 `[L2]`，实测 verdict=`L2 autoProbe=true`）。RAC-04 静态/单元闭环；真实 LuaLS 冒烟见 §16.6。

### 16.3 R2.2 / SR-07（intel 路径 UTF-8）

`src/intelligence` 内 `path.string()` / `.generic_string()` / `.u8string()` / `_dupenv_s` 全部清零（复核命令：`grep -rnE '\.(generic_string|string|u8string)\(\)|_dupenv_s' src/intelligence` → **0 命中**），统一使用 `npide::path::PathToUtf8` 与 `_wdupenv_s` + `npide::WideToUtf8`：
- `LspManager.cpp`：环境变量 `PATH`/`ProgramFiles`/`USERPROFILE`（`_wdupenv_s` + `WideToUtf8`，`:50-63`；PATH 条目 `PathFromUtf8`，`:200-211`）、executable/URI 路径键、openDocuments 键。
- `ContextDependencyResolver.cpp`：CMake/compile_commands/`.luarc.json` 路径；JSON 类输出用 `utf8GenericPath`（`PathToUtf8` 后统一 `/`，`:54-61`）保持 clangd 兼容并修复中文路径。
- `WorkspaceSymbolIndex.cpp` / `ProjectRootSniffer.cpp` / `DocumentAnalyzer.cpp` / `LspClient.cpp`：同规则替换；`LspClient::minimalEnvironment` 使用 `str::EqualsI` 匹配 `Path`（`LspClient.cpp:79-86`），修复 `PATH` 丢失。
- 回归：`tests/unit/intel_symbols.cpp`、`intel_resolver.cpp` 的路径键/JSON 期望同步更新；中文工程路径相关断言通过。

### 16.4 R3.3 / BR-08（Tree-sitter 查询懒编译）

- `TsEngine::grammarAvailable` 不再通过 `ts_query_new` 判断可用性，改为检查生成查询表字符串（`TsEngine.cpp:373-385`），空载/语言探测**不编译任何 TSQuery**。
- `QueryCache` 仍为进程级、线程安全（`std::mutex`），仅在首次真实高亮/作用域/折叠查询时按 `token:kind` 编译并缓存（`TsEngine.cpp:71-104`）；打开文档时的 `TsEngine::warmUp` 只预编译该语言所需 query（`TsEngine.cpp` warmUp）。
- 自动化证据：`tests/unit/intel_hardening.cpp` 的 `[lazy]` 用例，Release 单测实测 `compiledQueryCount` **0 → 探测全部语言后仍 0**；首帧/时延门槛见 §16.6 与 `docs/BENCHMARK.md`。

### 16.5 R2.4 / BR-09 / DEV-03（Batch 语法 + `-isystem`）

- Batch 接入：`LanguageRegistry` 中 `Batch treeSitter=true, token="batch"`（`LanguageRegistry.cpp:39`）；`TsEngine::languageFor` 绑定 `tree_sitter_batch`（`TsEngine.cpp:52-53`）；`HighlightMapper` 增加 vendor 查询 capture 映射（batch 组，`HighlightMapper.cpp`）。
- 结构/诊断：`DocumentAnalyzer` 为 Batch 追加行级引号/括号诊断（`unclosed-quote`/`unclosed-parenthesis`/`unbalanced-parenthesis`）；`BreadcrumbTracker` 用 `:label` 行扫描生成标签面包屑/outline/fold（`BreadcrumbTracker.cpp` `batchLabelScopes`）。
- `-isystem` 修复：`ContextDependencyResolver.cpp:451-457`，offset 8 + 可选 `=` 剥离；`-isystem/opt/inc` 不再截掉首字符。
- 自动化证据：`tests/unit/intel_batch.cpp`（6 用例/56 assertions，Debug+Release 绿）：`.bat/.cmd` 注册、keyword/variable/label 高亮、`@label` capture、引号/括号诊断、标签面包屑/outline/folds、`-isystem`/`-isystem=`/空格形式完整路径。RAC-09 闭环。

### 16.6 首帧与懒加载实测（Release / RelWithDebInfo）

命令：`ctest --test-dir build/intel2 -C RelWithDebInfo -R "npide_test_intel|npide_mock"` → **2/2 passed（4.4 s）**；Debug 同命令 → **2/2 passed（11.0 s）**；两个配置构建零警告。

| 指标 | 实测值（Release） | 门槛 | 结论 |
|---|---|---|---|
| 10k 行 C++ 文档首帧 analyze（渐进视口解析） | **1.75 ms** | < 40 ms | PASS |
| 10k 行 Lua/JSON 首帧 analyze | **2.86 / 2.81 ms** | < 40 ms | PASS |
| 第二帧补全 full parse | 35.9 / 38.9 / 13.3 ms | 单帧预算外延（deferred） | PASS |
| TsEngine 首帧解析（C++/Lua/JSON，warmup+best-of-7） | **32.24 / 33.16 / 8.78 ms**（CPU 31.25 ms） | < 40 ms | PASS |
| 单字符增量重解析 | **0.30 ms** | < 3 ms | PASS |
| 面包屑查询 | **0.0001 ms** | < 2 ms | PASS |
| 本地补全 | **4.03 ms** | < 30 ms | PASS |
| 空载 TSQuery 编译数（探测全部语言前后） | **0 → 0** | 空载 0 编译 | PASS |
| 首次惰性 fold/outline 查询（一次性） | C++ 59.5 ms / Lua 41.1 ms / JSON 0.57 ms（scopes+folds 回填，后续 ~0.0001 ms） | 延迟到查询时，不占首帧 | PASS（设计取舍） |

### 16.7 真实 LSP 联调（AC-10 / R4.4 / RAC-13）

- 官方 LuaLS **v3.19.2 win32-x64** 已就位（`_cache/test-tools/lua-language-server`，SHA256 `4a3dc851b3b31e7b75a23f645d1ba4a2137579a55f5fa4edbb17a3e2a6254044`）；`tests/unit/intel_lsp_real.cpp` 自动定位并跑通：
  - Ready **191.6 ms**（176.6–237.4 ms 区间），publishDiagnostics **3–8 条/Error=3**（延迟 ~0.66–0.84 s），completion **55–74 条**。
  - `LspClient::stop()` 修复为 `closeStdin()` → `AsyncJob::cancel()`（Job Object 整树 kill）→ `reset()`；实测 **shutdown=5.2–15.6 ms、cleanup=2.8–4.3 ms、leftover=0**（此前 15001.6 ms 清理失败已闭环）。
  - 测试清理改为“按镜像路径匹配的 PID 基线差集 + RAII 清理守卫”，失败/SKIP 不再泄漏 LuaLS；断言收紧为 `leftover=0` 且 `cleanupMs < 1000`。
- ASan 全量回归发现的 `FrameDecoder::next` container-overflow 数据竞争已修复：`LspClient::Impl` 新增 `decoderMutex`，`onOutput()` 对 `append+next+handleMessage` 整体加锁，`stop()` 在 reader join 后加锁 `reset()`；ASan 连续 3 次全量运行 **0 条 AddressSanitizer 报告**（详见 `docs/LSP-VERIFICATION.md` §9.2.1/§9.2.2）。
- 完整证据：`docs/LSP-VERIFICATION.md` §9.2。

### 16.8 残留项 / 需人工确认

1. **真实 LuaLS 运行证据**：已完成（v3.19.2，Ready 191.6ms / Error=3 / completion 55–74 / cleanup 2.8–4.3ms / leftover=0），见 §16.7 与 `docs/LSP-VERIFICATION.md` §9.2；ASan 下真实用例偶发 LuaLS 启动慢时按更长时间窗重试。
2. **SB-L01/L02** 洁净室/资产零提取仍为人工确认项（与 v1.0 相同）。
3. **ASan/Fuzz 运行**：`tests/fuzz/npide_fuzz_smoke` 目标与 `windows-x64-asan` 预设已就绪（见 `docs/ARCHITECTURE.md` v1.0.1 增补），但本报告未执行百万级变异运行 → 保留为人工/CI 门禁项。
4. `clangd --enable-config=false` 硬开关仍建议在集成阶段补（trusted 态读取工作区 `.clangd` 属允许行为）。
5. 手动添加 L3 工具链的构建执行策略（P1-3）不在本次安全修复范围，保持“安全拒绝”现状。

## 17 v1.3.0 安全复核增补（八次审查整改）

### 17.1 新增系统 API：Windows Compression API（`Cabinet.dll`）

v1.3.0 为压缩内嵌的 Tree-sitter 解析表，运行期首次使用某语言时调用
`CreateDecompressor` / `Decompress` / `CloseDecompressor`（`Cabinet.dll`，Windows 8+ 文档化
Compression API；v1.4.0 起语法表负载使用 LZMS 算法）。安全结论：

- **系统组件、零新增随包 DLL**：`Cabinet.dll` 是 Windows 系统 DLL（与 `user32`/`d2d1` 同级），
  `package.ps1` 的“非系统依赖必须为空”审计把 `CABINET.dll` 列入系统白名单后仍 PASS。
- **零第三方解压代码**：没有 vendor 任何压缩/解压实现，压缩负载只由自己的构建期 dumper 生成，
  且 dumper 在写盘前用同一 API 解压回读 `memcmp` 校验。
- **不引入外部输入面**：解压的 payload 是编译期内嵌常量（不是用户文件/网络数据）；目标长度由
  生成代码的常量给出，`Decompress` 输出长度不匹配即失败（fail-closed，`NPIDE_TABLES_FAILED`）。
- **网络红线不变**：`SV-12` 仍断言 PE 导入表 0 个网络 DLL（`WS2_32/WININET/WINHTTP/URLMON/CRYPT32` 等）。

### 17.2 进程启动红线复核（RED-05）

- `RED-05`（禁 `cmd.exe`/`powershell`/`ShellExecute`）保持不变，且 v1.3.0 的 **npm `.cmd` LSP shim**
  都没有破坏它：`LspManager::ResolveBatchShim()` 只做**静态文本解析**，从 shim 中提取 node.js 入口，
  然后由 `ProcessRunner` 直接 `CreateProcessW(node.exe, ...)`；解析失败即 fail-closed，**绝不回退到
  `cmd.exe`**。`tests/unit/intel_lsp_shim.cpp` 含“任何 launch plan 的 program 都不是 `.cmd/.bat`”的
  全局断言矩阵，并用本机真实 `node.exe` 完成一次 initialize/hover 往返。
- 生产代码仍无 `system()`/`popen`/`ShellExecute*`/`TrackPopupMenu` 调用（`grep` 证据见 §16 与
  `tests/security/sv_11_sv12_audit.cpp`）。

### 17.3 主题/外部规则与单 EXE 隔离复核

- `ThemeManager::clampThemeVisibility()` 现覆盖 `editorBackground`/`gutterBackground`/
  `gutterForeground`/`caret`（此前只兜底前景与 23 项 syntax），外部 JSON 置 `alpha=0` 不再让界面“隐身”。
- `SyntaxRuleEngine` 在 `NPIDE_STANDALONE_EMBED_ONLY=1` 下拒绝加载外部 `syntaxes/` 目录，
  且该宏同时下发给 `npide_intel_obj`（编译期闭环），单 EXE 产品不会读取产品目录外规则。

## 18 v1.4.0 安全复核增补（九次审查整改）

### 18.1 双模 ACP（`src/acp`）的边界

- **零网络**：`src/acp` 只经 stdio（NDJSON）与外部 Agent 通信，不引入 socket/WinHTTP/WinInet/URLMON 等导入；
  `tests/security/sv_11_sv12_audit.cpp` 的 PE 导入黑名单与 `package.ps1` 的“非系统依赖为空”审计继续覆盖
  链接 `npide_acp` 的所有产物。
- **零 Shell 启动**：外部 Agent 与终端命令一律经 `ProcessRunner`（`CreateProcessW` + 显式 `lpApplicationName`
  + Job Object + 句柄白名单），**绝不** `cmd /c`、`powershell -Command`、`ShellExecute`（RED-05 不变）；
  Agent 可执行文件须通过 `ToolchainTrustPolicy` 判定，L3（工作区/TEMP/下载/桌面/UNC/可移动盘）默认拒绝。
- **写入批准闸门**：Agent 的 `fs/write_text_file` 必须走 `session/request_permission` 宿主审批；UI 的红绿
  diff 预览卡默认焦点为“取消”，批准后写入进入同一个单步撤销事务组；未批准不得落盘。
- **路径护栏**：`fs/read_text_file`/`fs/write_text_file`/`terminal/create` 的 cwd 与目标路径全部经
  `PathSanitizer`（拒绝 `..` 越界、`.ssh`/`.git/config` 等敏感项、环路与设备名、Junction 唯一 ID 熔断）。
- **模式 B（`--acp-server`）**：无头模式不弹任何 `MessageBoxW`、日志绝不写 stdout（避免污染 NDJSON 通道）；
  对外暴露的构建/运行接口仍受 Workspace Trust 与 L1/L2/L3 工具链策略约束。

### 18.2 LSP 准入收紧的边界评估

- 新增的用户工具根（`.dotnet\tools`、`%APPDATA%\npm`、Python Scripts、`WindowsApps`、Go/LLVM/MinGW/nvm）
  仍受 `AclSafeUpToRoot` 判定：该判定现在区分“世界可写（Everyone/Users Modify）”与“Windows 非系统盘默认
  继承的 Authenticated Users 可写”，只对前者降级为 L3。
- Job Object 提交内存上限 4 GB（原 1.5 GB）用于容纳 Rust Analyzer/gopls 等大型服务端；仍为硬上限，
  超限由 Job 直接终止进程树，不会影响宿主。
- 仅向 LSP 子进程透传白名单环境变量（`PATHEXT/COMSPEC/HOME/CARGO_HOME/RUSTUP_HOME/GOPATH/GOROOT/
  DOTNET_ROOT/VIRTUAL_ENV/CONDA_PREFIX/PYTHONPATH/NODE_PATH/NVM_HOME` + 系统基础项），不继承全量宿主环境。
- npm `.cmd` shim 仍采用**静态解析 → `node.exe` 直启**，不调用 `cmd.exe`；解析失败 fail-closed。

### 18.3 基准与遥测

- `npide_bench` 的宿主自适应下限只影响测试判定，不改变产品行为；仍打印全部原始逐轮数据供审计。

## 19 v1.4.1 安全复核增补（十次审查整改）

### 19.1 ACP 系统级发现（`ACP-R10-01` / `SR-24`）的边界

- **零网络不变**：`AcpDiscovery` 只读取本地文件与枚举本地目录（`config.json`、`%APPDATA%`、`~/.acp`、
  Zed 配置、PATH 与包管理器安装根），源码不含 socket/WinHTTP/WinInet/URLMON/curl 等导入；单测对
  `AcpDiscovery.cpp` 做静态字符串断言，`npide_test_acp` 与 `package.ps1` 的 PE 零网络审计覆盖链接
  `npide_acp` 的全部产物。
- **发现不等于信任**：每条候选都带 `trustLevel`（L1/L2/L3）与 `needsApproval`；新纳入的
  WinGet Links / pnpm / bun / volta / fnm / Zed / Claude / OpenCode 等目录只作为 **L2 候选根**，
  仍逐级走 `ToolchainTrustPolicy` 的 ACL 校验；工作区/TEMP/下载/桌面/UNC/可移动盘（L3）一律不自动执行。
- **L3 手工审批**：用户手选的 L3 可执行文件在启动前必须经 `ModalCard` 风险确认（默认焦点"取消"），
  确认后显式 `options.manuallyApproved = true`；浏览对话框过滤器为 `可执行文件 (*.exe;*.cmd;*.bat)`，
  但仍由信任策略而非扩展名决定是否可执行。
- **Windows 批处理垫片**：`platform::BatchShimResolver` 静态解析 npm `.cmd`/`.bat`，只接受引号包裹且
  真实存在的 `.js/.mjs/.cjs` 入口，node 与入口分别过 `PathSanitizer` 与信任策略；**绝不执行**
  `cmd.exe`/`powershell`/`ShellExecute`（RED-05），解析失败 fail-closed（多义入口、未解析 `%VAR%`、
  非 Node shim、超 64 KB 均拒绝）。
- **外部档案容错**：`acp-agents.json`/Zed `settings.json` 为不受信输入，解析器逐条容错（畸形条目跳过、
  列表/字符串长度有界、不抛出）；档案中的路径不会自动获得高于 L2 的信任。

### 19.2 AgentPanel 输入隔离（`AGENT-R10-02` / `SR-26`）

- 输入/IME 仅在 `AgentPanel::visible() && focused()` 时被面板消费；点击面板外立即 `setFocused(false)`
  交还焦点，`Ctrl+V`/中文输入不再落入背景源码缓冲（v1.4.0 的 `Ctrl+V` 篡改源码路径已消除）。
- 面板内单行编辑只操作面板自有 UTF-8 缓冲（Win32 UTF-16 剪贴板转换、代理对完整合成），不触碰
  `TextDocument`；`session/request_permission` 仍是**写盘唯一闸门**，批准后由宿主以单个 Undo 组应用。
- 跨线程读取编辑器实时缓冲/应用写入改为 `queueUiTask` + `std::promise` 编排到 UI 线程（30 s 上限），
  消除 ACP 传输线程直接遍历 `tabs_`/Undo 组的数据竞争。

### 19.3 `--acp-server` 信任门（`ACP-R10-03` / `SR-25`）

- 无头模式不再硬编码 `workspaceTrusted=true`：由 `TrustStore` 判定；非受信工作区 `fs/write_text_file`
  返回 `-32000` 且无落盘；受信工作区可加载工具链缓存快照与结构化 `BuildPreset`。
- 写入采用同目录临时文件 + `MoveFileExW(MOVEFILE_REPLACE_EXISTING)` 原子替换，不产生半写文件；
  `AcpWorkspace` 放行工作区内 `build/`/`dist/`/`out/`/`target/`（构建产物合法读写），但继续拒绝
  `.git`/`.ssh`/`.gnupg`/`.aws`/`.env` 等敏感项与 `..`/设备名/逃逸路径。
- `JsonRpcId(null)` 与 `"id":0` 不再碰撞；超长 NDJSON 帧丢弃到换行且同批后续合法请求继续应答
  （不会因一条坏帧卡死整个会话）；`kAcpMaxSessionUpdates`/`kAcpCrashCircuitThreshold` 真实接入。

### 19.4 体积与发布卫生（`CORE-R10-01` / `CLEAN-R10-01` / `BR-91`）

- `GrammarTableRuntime::g_lastBlock` 改 `std::atomic<void*>`（release/acquire），两门语法并发首载不再
  有非原子指针访问（TSan 事实上的数据竞争已消除；ASan 并发用例 0 告警）。
- 体积工程仅调整代码生成策略（`/O1 /Os /Gy` 用于 UI/ACP/toolchain/security/platform，热点
  editor/core/intel 仍 `/O2`），不改变任何安全行为；PE 加固（CFG/ASLR/DEP/`/GS`/HighEntropyVA/
  Guard CF）、静态 CRT、零网络导入审计保持 PASS。
- 发布卫生：`package.ps1` 打包前整体清空 `dist/`、重新生成 SBOM 并断言无 `MISSING`、打包后校验
  `dist/**` 零 `userdata/`/日志残留；`audit_security.ps1`/`ui_smoke.ps1` 不再硬编码个人 VS 路径。

## 20 v1.4.2 安全复核增补（十一次审查 Track A）

### 20.1 ACP 诊断通道不泄露敏感信息（`ACP-R11-01` / `BR-94`）

- `stderrTail_` 有界（≤2 KiB）且每行进 `SanitizedLogger` 脱敏（token/password/proxy credentials、
  绝对用户目录替换为 `<home>`）；只用于错误消息与聊天区首因展示，不写语言服务 NDJSON stdout、不落盘。
- `lastExitCode` 只暴露退出码（数值），不暴露命令行；failure 消息中的路径经脱敏。
- `AcpProfileSettings.env` 白名单式注入：核心安全变量（PATH/SystemRoot/COMSPEC/PATHEXT/OS/USERPROFILE
  等）不可被档案覆盖；键值长度、数量有界，避免通过环境块注入超长/半截变量；注入仍经
  `ProcessOptions::environment` 与继承父环境，不经 `cmd.exe`（RED-05 不变）。

### 20.2 信任策略所有权与工作区切换（`ACP-R11-01` / `BR-94`）

- `std::shared_ptr<const ToolchainTrustPolicy>` 按值跨线程持有：ACP 传输线程持快照，UI 线程在切换
  工作区时重建新快照；旧连接不会读到被释放的策略，也不会在切换后错误地使用新工作区信任（快照与连接
  一一对应，最小权限）。
- 面板级崩溃熔断（`AgentCrashCircuit`，按程序路径 120 s/3 次）只影响"自动启动"，用户仍可在 ⚙ 中手动
  重置并显式重试；不改变 `ToolchainTrustPolicy` 的 L1/L2/L3 执行判定。

### 20.3 LSP 进程代次隔离（`LSP-R11-01` / `BR-98`）

`lsp::ProcessGeneration` 保证"停止→重启"窗口内旧进程的滞后 `onExit` 被分类为 `Stale` 直接丢弃：既不把
新会话误标 `Failed`，也不虚增熔断计数（避免安全熔断被误导性退出放大或意外清零）。`cancelled` 退出
永远不进崩溃计数。

### 20.4 构建/发布脚本的注入面（`CLEAN-R11-01` / `BR-101`）

- `verify_all.sh`/`integration_check.sh` 不再信任硬编码路径；`CMAKE_BIN_DIR` 只接受显式环境变量或
  `command -v cmake` 结果，并通过 `-x` 校验可执行位；候选路径失败时 fail-closed（退出码 2），不会
  静默使用未知二进制。
- `package.ps1` 从 `CMakeLists.txt` 单一来源派生版本，SBOM 在打包前由 `gen_sbom.sh` 重新生成并断言
  "无 MISSING 且版本匹配"，避免旧 SBOM 被静默打进发布包；打包前整体清空 `dist/`、打包后在临时副本
  目录做 E2E 并断言 `dist/**` 零 `userdata/`/日志残留。
- 文档与脚本中 0 处私人盘符路径（`D:\VS2026` 等仅作为环境不可用时的显式回退候选，且需真实存在）。

### 20.5 Track B 的安全事实（停闸状态，`BR-102` / `RAC-92`）

- 独立仓库 `NotePad-LiteIDE-rs` 的 gpui PoC `dumpbin /dependents` 实测导入表**无网络 DLL**
  （无 WS2_32/WINSOCK/WININET/WINHTTP/URLMON），符合 RED-11；静态 CRT、Windows 子系统、`Cargo.lock`
  锁定全部依赖版本。
- 但单 EXE 7,146 KB 超过 6,500 KB 红线，按审查要求**停闸**，未进入 T4.2–T4.5；在得到项目方对"裁剪
  gpui 或放宽 v2.0.0 体积红线"的裁决前，Track B 不产生可发布产物，也不改变 Track A 的安全基线。

## 21 v1.4.3 安全复核增补（十二次审查 + `EXT-AGENT-01`）

### 21.1 活体外部 Agent 接口的授权面（`EXT-AGENT-01` / `SR-32`）

- **默认关闭**：`settings.acp.externalAgentApi=false` 时不创建监听管道、不写 manifest、不启用 attach 分流；
  安全默认与"误开启成本"均为 fail-closed。
- **本机当前用户独占**：命名管道 DACL `D:(A;;GA;;;OW)`（OWNER RIGHTS 全权），其他用户/匿名无法连接；
  manifest 与 `run/` 目录 ACL 为 OWNER RIGHTS / Protected+OWNER。
- **双因素发现**：客户端需同时拿到 owner-only manifest（pid/pipe/token）与 256-bit CSPRNG 令牌；
  错令牌/未 `initialize` 一律 `-32001`，4 MiB 超长帧 `-32002` 且不污染后续请求。
- **路径护栏**：全部方法复用 `ResolveWorkspacePath`（workspace 逃逸、junction、`.ssh`/`.gnupg`/`.aws`/`.env`/
  `CON` 等设备名拒绝）；`fs/write_text_file` 与 `editor/applyEdits` 均走宿主信任策略与只读/大文件保护。
- **不抢焦点**：`editor/open` 的 `activateWindow` 默认 false，bridge 与 host 都不调用 `SetForegroundWindow`；
  状态栏仅轻提示（`setTransientMessage`），不弹模态。
- **零网络**：传输仅本机 Named Pipe + stdio；导入表新增仅有系统 `bcrypt.dll`（CSPRNG），
  WS2_32/WSOCK32/WININET/WINHTTP/URLMON 命中 0（打包 EXE 实测）。

### 21.2 环境变量隔离（`AGENT-R12-01` / `BR-103`）

`AgentPanel` 变更程序路径即清空 `selectedProfile`，`Launch()` 再做 `(program, argumentsText)` 双因子校验，
保存档案的 `env` 只会在 program 完全一致时注入；核心变量（PATH/SystemRoot/COMSPEC/PATHEXT/OS/
USERPROFILE 等）继续由 `SanitizeEnv` 屏蔽。回归断言：A 档案 env 变量在 B 程序中计数为 0。

### 21.3 迁移与竞态（`BUILD-R12-01` / `LSP-R12-01`）

- `/IMPLIB:`/`/INCREMENTAL`/`/DEFAULTLIB:`/`/DYNAMICBASE`/`/debug` 等真实链接开关不再被误解析为
  include/define，避免把攻击者可控的路径/宏塞进编译命令行；`/LIBPATH:` 仍受 `libraryDirs` 管理。
- `LspClient` 的 decoder 复位入 `decoderMutex`、`initializeId` 原子化并在读线程启动前写入，消除并发启停
  的数据竞争（UB 面）。

### 21.4 发行卫生（`CLEAN-R12-01` / `BR-106`）

- `dist/**` 不再残留运行期 `userdata/`（含会话/日志）；`verify_all.sh` 运行后主动清理；打包前整体清空。
- 脚本零私人路径、CMake/版本单一来源、SBOM 打包前重生成并断言版本一致；`integration_check` 增加
  `npide_acp_obj` 并把并行度限制为 4（避免构建机过载）。

## 22 v1.4.4 安全复核增补（十三次审查）

### 22.1 活体接口信任门禁（`LIVE-R13-05` / `SR-34`）

- 全部文档操作（read/open/applyEdits/save/close/fs-*）入口硬校验 `workspaceTrusted()`；未受信工作区
  返回以 `kUntrustedWorkspaceError` 开头的 -32000，**传输层仍启动**以便返回结构化错误（不暴露文件内容）。
- `trustPolicy()` 永不为 null：无缓存时按当前 workspaceRoot 构造只读快照，`extraBlockedRoots`（受限盘/
  UNC 根）始终生效。
- **写权限**：`permissionMode == "readOnly"` 拒绝一切写；默认 `confirmWrite=true` 时非交互活体通道按只读
  处理（无法弹权限卡），只有用户显式设置 `confirmWrite=false`（预授权）才允许 write/apply/save。
- 路径经 `ResolveWorkspacePath`（workspace 逃逸/junction/`.ssh`/`.gnupg`/`.aws`/`.env`/`CON` 拒绝）。

### 22.2 管道与清单加固（`LIVE-R13-07` / `LIVE-R13-11` / `SR-34`）

- 首实例 `FILE_FLAG_FIRST_PIPE_INSTANCE` 防抢占；SDDL `D:P(A;;GA;;;OW)` 仅 OWNER RIGHTS 且阻断父目录
  ACE 继承；DACL 构造/设置失败即 `Start()` 失败（移除所有 `nullptr` Fail-Open）。
- 256-bit 令牌 CSPRNG 生成；比对使用 `std::size_t` 长度异或 + 全字节累积（防长度截断旁路）；`raw` 令牌
  `SecureZeroMemory` 擦除；manifest 删除前读回并校验 pid+token 属于本实例（防 TOCTOU 误删）。
- 4 MiB 出站响应上限与 4 MiB 入站帧上限分别常量化；超限响应保留原请求 id（便于客户端关联）且不影响
  同连接后续请求。

### 22.3 非模态与 DoS（`LIVE-R13-06` / `LIVE-R13-09` / `BR-110`）

- 外部接口专用 quiet 原语绝不弹 `MessageBoxW`、`focusTab=false` 不切标签/不抢焦点；后台/最小化仍可编辑
  （实测 `foreground=0,minimized=1`）。
- `readFile` 先 `file_size` 预检（17 MiB 15 ms 拒绝），避免整盘读入内存 DoS；队列满时同步执行/不丢弃，
  防止请求 30 s 挂死；EOF 纯追加也派发 LSP `notifyChange`，避免内存与磁盘/诊断不一致。
