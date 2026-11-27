# NotePad-LiteIDE 架构说明书

| 项 | 内容 |
|---|---|
| 文档编号 | `ARCH-NPIDE-001` |
| 版本 / 日期 | `v1.4.4` · 2026-11-27（§19 十三次审查活体接口收敛后的结构） |
| 对应基线 | `REQ-NPIDE-001` / `SOW-NPIDE-001` / `SEC-NPIDE-001` |
| 代码规模（审计时） | `src/` 81 个 `.cpp` + 公共头；`third_party/` 全离线 vendor（tree-sitter 0.25.10 + 8 grammars、nlohmann/json、Catch2、PCRE2） |
| 配套文档 | `docs/SEC-CODE-AUDIT.md`（安全红线静态审计）、`docs/LSP-VERIFICATION.md`（LSP mock 端到端验证）、`docs/SBOM.md`（依赖与许可证）、`docs/ACCEPTANCE.md`（验收矩阵）、`cmake/Dependencies.lock` |

> 本文档描述 **已实现** 的物理架构、模块依赖、关键数据流、线程模型与安全边界。实现细节以源码为准；与需求/安全文档的偏差在 §12 列出。

---

## 1 设计目标与不可协商约束

| 约束 | 来源 | 架构落点 |
|---|---|---|
| C++20 / 原生 Win32 / Direct2D-DirectWrite / 无托管运行时 | NFR-05/06 | `CMAKE_CXX_STANDARD 20`、`src/ui` D2D 渲染、`/MT` 静态 CRT |
| 单 `.exe` 静态内嵌（含语法查询） | Q-05 | tree-sitter + 语法包静态链接；`cmake/GenerateQueries.cmake` 将 `.scm` 编译进二进制 |
| 100% 离线、零遥测、LSP 仅 stdio | SB-P01 / RED-11 | 全仓库无网络 API；`LspClient` 仅匿名管道 |
| 标准用户权限、系统零污染 | SB-O01/O03 / RED-02/03/12 | `app.manifest` `asInvoker`；无注册表/环境变量写入 |
| 工作区零信任 + 编译器三级路径信任 | SB-I01 / SB-C01 / RED-04/07 | `WorkspaceTrust` 状态机 + `ToolchainTrustPolicy` L1/L2/L3 |
| 所有外部执行经 `CreateProcessW` + Job Object，零 Shell | SB-C05/C06 / RED-05/06 | 唯一执行器 `platform::ProcessRunner` |
| 大文件/畸形输入抗 DoS | SB-D03 / RED-09 | `security::limits` 阈值 + 各层降级/熔断 |
| 非 UI 层禁止依赖 UI/绘制 | NFR-09 | `cmake/BoundaryCheck.cmake` configure 期强制 |

---

## 2 分层架构

```mermaid
flowchart TB
    subgraph App["应用层 src/app"]
        A1["main / App：路径、单实例、线程池、服务装配"]
        A2["CommandLine：CLI / --safe-mode / --smoke / --benchmark"]
    end
    subgraph UI["UI 层 src/ui（Win32 + D2D）"]
        U1["MainWindow / AppShell / CommandController"]
        U2["EditorViewport / ViewModel / TabBar / MenuBar"]
        U3["BreadcrumbBar / IntelliSensePopup / QuickJumpPopup / FindReplaceBar"]
        U4["BuildPanel / ToolchainDialog / StatusBar / FileTreePanel / ThemeManager"]
    end
    subgraph Intel["智能层 src/intelligence"]
        I1["LanguageRegistry / HighlightMapper / TsEngine"]
        I2["DocumentAnalyzer / BreadcrumbTracker"]
        I3["DiagnosticBus / AutoFixEngine / CompletionEngine"]
        I4["ProjectRootSniffer / ContextDependencyResolver / WorkspaceSymbolIndex"]
        I5["LspProtocol / LspClient / LspManager"]
    end
    subgraph Toolchain["工具链层 src/toolchain"]
        T1["ToolchainProber（MSVC/Clang/GCC/Lua/构建器/多语言）"]
        T2["ToolchainCache / BuildEnvBuilder（指纹+内存环境块）"]
        T3["BuildManager / IsolatedBuildRunner / CompilerFlagPolicy / OutputParser"]
    end
    subgraph Editor["编辑层 src/editor"]
        E1["TextDocument（PieceTable + Undo 组 + 原子保存）"]
        E2["ViewModel（滚动/换行/坐标）"]
        E3["SearchEngine（单文件/工作区搜索）"]
        E4["TextEditOperations（缩进/注释/移动/大小写）"]
    end
    subgraph Base["平台 / 安全 / 核心"]
        P1["platform：ProcessRunner / FileWatcher / AtomicFileWriter / KnownFolders / DPI / IME / RegistryQuery"]
        S1["security：WorkspaceTrust / ToolchainTrustPolicy / PathSanitizer / SanitizedLogger / Limits"]
        C1["core：Types / Encoding / TextCodec / PieceTable / ConfigStore / SessionManager / ThreadPool / Log / StringUtil / PathUtil"]
    end
    TP["third_party：tree-sitter + grammars / nlohmann_json / PCRE2 / Catch2"]

    App --> UI
    UI --> Toolchain
    UI --> Intel
    UI --> Editor
    Toolchain --> S1
    Toolchain --> P1
    Intel --> Editor
    Intel --> S1
    Intel --> P1
    Editor --> S1
    Editor --> P1
    P1 --> S1
    P1 --> C1
    S1 --> C1
    Editor --> C1
    Intel --> C1
    Toolchain --> C1
    Intel -.-> TP
    Editor -.-> TP
```

### 2.1 模块依赖（CMake 真实链接关系）

```mermaid
graph TD
    core["npide_core (+npide_json)"]
    sec["npide_security"] --> core
    plat["npide_platform"] --> core
    plat --> sec
    edit["npide_editor (+npide_pcre2)"] --> core
    edit --> plat
    intel["npide_intel (+npide_treesitter, grammars)"] --> core
    intel --> edit
    intel --> sec
    intel --> plat
    tool["npide_toolchain"] --> core
    tool --> sec
    tool --> plat
    ui["npide_ui (+d2d1/dwrite/dwmapi/...)"] --> core
    ui --> edit
    ui --> intel
    ui --> tool
    ui --> sec
    ui --> plat
    exe["NotePadLiteIDE.exe"] --> ui
```

| 规则 | 实施方式 |
|---|---|
| 依赖只能向上、禁止环：core ← security ← platform；core/platform ← editor；core/editor/security/platform ← intelligence；core/security/platform ← toolchain；全部 ← ui；exe 仅链接 ui | 各模块 `target_link_libraries`（根 `CMakeLists.txt:53-126`） |
| 非 UI 层不得包含 UI/绘制头（`ui/`、`d2d1.h`、`dwrite.h`、`dwmapi.h`、`commctrl.h`、`imm.h`…） | `cmake/BoundaryCheck.cmake`：configure 期 grep 命中即 `FATAL_ERROR`；构建日志 `NFR-09 boundary check: non-UI layers clean` |
| 线程/句柄/解析树全部 RAII | `core/ThreadPool`、`TsTree`/`TSParser` 封装、`ScopedHandle`/`UniqueHandle`/`ProcessHandles` |
| 第三方源码仅经 vendor 静态链接，不联网 | `cmake/Dependencies.cmake` + `third_party/`；`Dependencies.lock` SHA256 |

---

## 3 目录结构与职责

```text
NotePad-LiteIDE/
├─ CMakeLists.txt / CMakePresets.json     # 目标矩阵、预设（debug/release/asan）
├─ cmake/                                 # 编译策略/依赖锁定/查询嵌入/架构边界检查
├─ resources/                             # app.manifest(asInvoker/PerMonitorV2)、原创 app.ico、themes/*.json、app.rc.in
├─ third_party/                           # tree-sitter + 8 grammars、nlohmann_json、Catch2、PCRE2（vendor+SHA256）
├─ src/
│  ├─ core/        # 纯逻辑：Types/Encoding/TextCodec/PieceTable/StringUtil/PathUtil/ConfigStore/SessionManager/ThreadPool/Log
│  ├─ security/    # WorkspaceTrust、ToolchainTrustPolicy、PathSanitizer、SanitizedLogger、Limits
│  ├─ platform/    # Win32 边界：ProcessRunner、FileWatcher、AtomicFileWriter、KnownFolders、Dpi、ImeBridge、RegistryQuery
│  ├─ editor/      # TextDocument、ViewModel、SearchEngine、TextEditOperations
│  ├─ intelligence/# LanguageRegistry、TsEngine、DocumentAnalyzer、BreadcrumbTracker、HighlightMapper、DiagnosticBus、
│  │              # AutoFixEngine、CompletionEngine、ProjectRootSniffer、ContextDependencyResolver、WorkspaceSymbolIndex、
│  │              # LspProtocol、LspClient、LspManager
│  ├─ toolchain/   # ToolchainProber 家族、ToolchainCache、BuildEnvBuilder、BuildManager、IsolatedBuildRunner、CompilerFlagPolicy、OutputParser
│  ├─ ui/          # MainWindow/AppShell、D2D 视口、主题、面板、IntelliSense、面包屑、构建面板、工具链对话框
│  └─ app/         # main/App 装配、命令解析、单实例 IPC
├─ tests/          # unit（core/editor/intel/toolchain/security/platform）、security(SV-*)、bench、mock(mock LSP)、fuzz
├─ tools/          # build.sh、fetch_dependencies.sh、gen_sbom.sh、integration_check.sh、audit_security.ps1、package.ps1、make_icon.py
└─ docs/           # ACCEPTANCE / SBOM / SEC-CODE-AUDIT / ARCHITECTURE / LSP-VERIFICATION / screenshots
```

---

## 4 核心对象与所有权

| 对象 | 所有者 / 生命周期 | 线程与共享方式 |
|---|---|---|
| `core::PieceTable` / `editor::TextDocument` | `MainWindow::TabState` 持 `shared_ptr<TextDocument>`；文档内 PieceTable 单一所有者 | UI 线程独占；后台通过 `TextDocument::snapshot()` 获取 `shared_ptr<const std::string>` 不可变快照（缓存至下次编辑） |
| `core::ThreadPool` | `App` 持有一个后台池（`hardwareThreadCount()`） | `post`/`submit`；所有重活（索引、搜索、探测、构建输出、LSP IO）走池 |
| `intelligence::DocumentAnalyzer` | 每 Tab 一个（`TabState.analyzer`） | UI 线程独占；内部持有 `TsEngine`（每语言 TSParser）、解析树、Tracker、`AnalysisResult` |
| `intelligence::DiagnosticBus` | `App` 单例（`shared_ptr`，注入 UI/intel/toolchain） | 内部 `std::mutex`；`replace(source,file,...)` 去重 + `notify(file)`；监听器列表拷贝后回调 |
| `intelligence::WorkspaceSymbolIndex` / `LspManager` / `WorkspaceSearcher` | App 单例 | `WorkspaceSymbolIndex` 内部互斥 + 线程池后台任务；`LspManager` 内部互斥 + `LspClient` 后台回调；`WorkspaceSearcher` generation 取消 |
| `platform::ProcessRunner::AsyncJob` | 调用者（`BuildManager`/`IsolatedBuildRunner`/`LspClient`）持有 `unique_ptr` | 输出/退出回调在 pool 线程；Job Object 保证销毁/取消时整树清理 |
| `intelligence::TsTree` | `DocumentAnalyzer` / `WorkspaceSymbolIndex` 局部 | RAII 封装 `TSTree*`；增量解析时保留旧树 + `ts_tree_edit` |
| `security::SanitizedLogger` | `App` 安装为全局 `Log` sink | 内部锁 + 环形缓冲；写前脱敏，文件按 4 MiB 轮转 |
| `AppPaths` | `App` 持有，值拷贝注入各服务 | 纯数据：`baseDir/localDir/cacheDir/sessionDir/draftDir/buildCacheDir/emptySandboxDir/...` |

**数据不可变性**：编辑器文本跨线程只以 `TextDocument::snapshot()` 的只读 `shared_ptr` 形式共享；`AnalysisResult` 由 UI 线程消费，不跨线程传递；诊断、符号记录均为值拷贝。

---

## 5 关键数据流

### 5.1 编辑输入链路（FR-07/09/11/12/14/20/21）

```mermaid
sequenceDiagram
    participant U as 用户输入(UI线程)
    participant V as EditorViewport
    participant D as TextDocument
    participant FX as AutoFixEngine(L0)
    participant AN as DocumentAnalyzer
    participant TS as TsEngine/Queries
    participant TR as BreadcrumbTracker
    participant DB as DiagnosticBus
    participant CE as CompletionEngine
    participant UI as 绘制/浮层

    U->>V: WM_KEYDOWN/WM_CHAR/IME
    V->>FX: onCharacterTyped/onBackspace/onEnter(snapshot)
    FX-->>V: MicroEdit(edits, caretAfter) 或 null
    V->>D: applyEdits(edits, recordUndo=true) 单 Undo 组
    D-->>AN: DocumentChange(offset/removed/inserted/old/newRevision)
    AN->>AN: notifyChange() 合并脏区
    AN->>TS: ts_tree_edit + 增量 parse（40ms 预算/取消标志）
    TS-->>AN: 新 TSTree / timedOut
    AN->>TS: 视口±padding 高亮 query（+词法打底双层）
    AN->>TR: 解析树 scope 查询 / JSON scanner
    AN-->>DB: publishSyntaxDiagnostics(source="tree-sitter")
    AN-->>V: AnalysisResult{highlights,folds,brackets,outline,breadcrumbs,diagnostics,degraded}
    CE-->>V: 本地补全(≤5ms)/LSP merge
    V->>UI: D2D 绘制 span/波浪线/彩虹括号/面包屑/补全浮层
```

要点：
- 高亮为 **双层管线**：词法状态机全覆盖（注释/字符串/数字/关键字）+ tree-sitter capture 覆盖（`HighlightMapper` 将 `@keyword/@type.builtin/...` 映射 `StyleId`）；无 grammar 语言走纯词法并 `treeSitterAvailable=false`。
- 增量：`DocumentAnalyzer` 用合并后的单个 `TSInputEdit`（旧树 + `ts_tree_edit`）只重解析脏区；快照文本经 `TSInput` 零拷贝读取。
- 降级：>20 MB/50 万行/单行 100 KB/嵌套 256 层/解析超预算 → `AnalysisResult.degraded=true` + 中文原因，仅视口词法高亮。

### 5.2 打开文件 / 工程嗅探 / Workspace Trust（FR-16/17/19，SB-I01/I02）

```mermaid
sequenceDiagram
    participant U as 用户(打开文件/文件夹)
    participant MW as MainWindow
    participant PS as PathSanitizer
    participant SN as ProjectRootSniffer
    participant WT as WorkspaceTrust
    participant DR as ContextDependencyResolver
    participant TC as ToolchainCache/Policy

    U->>MW: 文件/目录/拖放/CLI
    MW->>PS: validateOpenPath（NUL/控制符/ADS/设备名/长路径）
    MW->>SN: sniff(path, boundaryRoots)
    SN-->>MW: ProjectInfo{root,buildSystem,language,markers,reason}
    MW->>WT: isTrusted(root) / capabilities
    alt 受限态
        MW-->>U: 顶部“受限安全模式”横幅；仅编辑/高亮/本地补全
    else 已信任
        MW->>DR: setProjectInfo + setToolchainContext + buildDependencyContext
        DR-->>MW: DependencyContext{includeDirs,defines,std,virtual compile_commands.json,.luarc.json}
        MW->>TC: 选择受信任工具链（L1/L2）
        MW->>MW: 启动后台符号索引/LSP（如可用）
    end
```

- 嗅探硬边界：**≤5 层**、盘符根、`%USERPROFILE%/%SystemRoot%/%ProgramFiles%/%APPDATA%/%TEMP%/Desktop/Downloads` 止步、`PathSanitizer::CycleGuard`（volume+fileIndex）断环路。
- 依赖解析纯静态：只读 `CMakeLists.txt`/`compile_commands.json`/Lua 路径，绝不执行 `cmake/lua/cargo`（SB-I04）。

### 5.3 构建链路（FR-23～FR-28，SB-C01～C07，RED-04/05/06/07）

```mermaid
sequenceDiagram
    participant U as 用户(F7/Ctrl+F7/状态栏)
    participant MW as MainWindow
    participant WT as WorkspaceTrust
    participant BM as BuildManager
    participant TP as ToolchainTrustPolicy
    participant BE as BuildEnvBuilder
    participant IR as IsolatedBuildRunner
    participant PR as ProcessRunner
    participant OP as OutputParser
    participant DB as DiagnosticBus/BuildPanel

    U->>MW: 触发构建
    MW->>WT: 未信任? 弹窗显式信任确认（否则拒绝）
    MW->>BM: startBuild(target)
    BM->>TP: 校验工具链 trust != L3（classify/ACL）
    BM->>BE: build(toolchain) 内存环境块（不执行 vcvars；<10ms 命中缓存）
    BM->>IR: BuildCommand{绝对 exe, args, env, 隔离 CWD=构建缓存, timeout 10min, mem 4GB}
    IR->>PR: start()（CreateProcessW + CREATE_SUSPENDED + JobObject + 最小环境 + 隐藏窗口）
    PR-->>IR: stdout/stderr 管道流
    IR->>OP: 逐行解析编译器诊断
    OP-->>DB: Diagnostic(source="cl.exe"/"clang"/...)
    IR-->>BM: 退出码/取消/超时
    BM-->>MW: BuildOutcome（可 F5 运行构建产物）
```

### 5.4 符号索引 / F12 / 搜索（FR-18 / FR-04）

```mermaid
flowchart LR
    Start["WorkspaceSymbolIndex.start(root, trusted)"] --> Walk["线程池后台遍历：黑名单+CycleGuard+上限30k/2MB"]
    Walk --> Parse["每文件 TsEngine 解析 + scope/tags 提取（C/C++/Lua/JSON/CMake/PS/Markdown）"]
    Parse --> Map["definitions/References/fileOutline（互斥保护）"]
    Map --> Q1["F12 findDefinitions(name)（同类/同文件优先）"]
    Map --> Q2["Shift+F12 findReferences(name)"]
    Map --> Q3["Ctrl+T search(fuzzy)"]
    Map --> Q4["Ctrl+Shift+O outlineFor(file)"]
    Retired["受限态：不遍历，仅 updateFile(已打开文档)"] --> Map
```

- 文件遍历：`skip_permission_denied` + 跳过 symlink/junction + 黑名单 + `PathSanitizer::fileIdentity` 去重 + `limits::kMaxIndexedFiles`；可 `stop()` 取消。
- 工作区文本搜索：`SearchEngine` 后台枚举（同护栏）→ 逐文件解码/二进制跳过/上限 → 结果集流式回调 UI。

### 5.5 LSP 链路（FR-08/13/14/15/18/19，SB-I05）

```mermaid
sequenceDiagram
    participant UI as MainWindow
    participant LM as LspManager
    participant LC as LspClient
    participant PR as ProcessRunner
    participant S as 本地 LSP(clangd/lua-language-server/rust-analyzer)
    participant DB as DiagnosticBus

    UI->>LM: discoverAsync（L1/已信任 L2 路径；无工作区时仅 L1）
    UI->>LM: openDocument(doc, lang, DependencyContext, workspaceTrusted)
    LM->>LM: TrustPolicy 校验 + 选择服务器；L1/L2 过滤
    LM->>LC: start(config{exe,rootUri,initializationOptions,workspaceSettings})
    LC->>PR: start(CreateProcessW, interactiveStdin, hideWindow, 最小环境, CWD=服务器目录, JobObject, 内存软限1536MB)
    LC->>S: initialize → initialized → workspace/didChangeConfiguration
    LC->>S: didOpen/didChange(full)/didClose（Ready 前排队，Ready 后下发）
    S-->>LC: publishDiagnostics
    LC-->>LM: 诊断回调（UTF-16）
    LM->>LM: Utf16ColumnToUtf8Column + 文档行 → core::Diagnostic
    LM-->>DB: replace(serverName, file, diags) + notify
    UI->>LM: requestCompletion/Definition/Hover/CodeAction/SemanticTokens
    LM->>LC: JSON-RPC 请求（UTF-16 position）
    S-->>LC: 结果 JSON
    LC-->>LM: 解码后的 LSP 类型
    LM-->>UI: 回调（后台线程 → UI marshal）
```

- 同一进程 60 s 内异常退出 **3 次 → `CircuitOpen`**，此后 `start()` 拒绝拉起（RSK-05）；Job Object 保证强杀/崩溃不留孤儿。
- 仅 stdio 匿名管道，无网络监听；`--crash-after/--slow-ms/--inject-bad-frame` mock 端到端证据见 `docs/LSP-VERIFICATION.md`。

### 5.6 诊断聚合（FR-13）

| 来源 source | 产生者 | 写入路径 |
|---|---|---|
| `tree-sitter` | `DocumentAnalyzer`（ERROR/MISSING、JSON scanner） | `DiagnosticBus::replace("tree-sitter", displayPath, dedup)` |
| `clangd` / `lua-language-server` / `rust-analyzer` | `LspManager` 诊断回调（UTF-16→UTF-8） | `DiagnosticBus::replace(serverName, file, dedup)` |
| `cl.exe` / `clang` / `gcc` … | `toolchain::OutputParser` → UI BuildPanel/诊断总线 | `DiagnosticBus::replace(compilerSource, file, ...)` |

`DiagnosticBus` 按 `(file, source)` 存储、`replace` 时去重排序；UI 用 `forFile(displayPath)` 合并多源、按严重级过滤，`addListener` 触发重绘/状态栏计数。

---

## 6 线程模型

| 线程 | 来源 | 负责 | 禁止 |
|---|---|---|---|
| **UI 线程** | `ui::runApplication` 消息循环 | 全部 Win32/D2D 调用、`TextDocument`/`PieceTable` 编辑、`DocumentAnalyzer::analyze`、`CompletionEngine::complete`、`AutoFixEngine`、`ViewModel`、`BreadcrumbBar` 等 UI 对象 | 阻塞式重活（文件 IO 大块、进程等待、网络（无）） |
| **后台池（ThreadPool）** | `App`（`hardwareThreadCount()`） | 符号索引、工作区搜索、工具链探测、构建输出/进程等待、LSP 管道读写与析构回调、文件监听回调 | 直接修改文档/UI 对象；跨线程回调必须 marshal（`queueUiTask`/`PostMessage`） |
| **ProcessRunner I/O 线程** | `platform::ProcessRunner::start`（池内） | 读 stdout/stderr 管道、超时/取消监控、退出回调 | 直接操作 UI |
| **LSP 回调线程** | 同上（经 `LspClient` 回调） | 解析帧、诊断/补全回调 | 直接操作 UI（`LspManager` 回调由 UI marshal） |
| **FileWatcher 线程** | `ReadDirectoryChangesW` + 池 | 触发 `pollExternalChanges`（marshal 到 UI） | 直接刷新 UI |

线程安全约定（与 `SEC-CODE-AUDIT.md` §9 一致）：

| 组件 | 线程安全 | 机制 |
|---|---|---|
| `DiagnosticBus` | 是 | `std::mutex`，回调前拷贝监听器列表 |
| `ThreadPool` | 是 | 内部队列+条件变量；`submit` 返回 future |
| `ProcessRunner` | 是 | RAII 句柄、Job Object、池回调 |
| `WorkspaceSymbolIndex` / `WorkspaceSearcher` / `LspManager` | 是 | 内部互斥 + 后台任务；上下文用共享状态对象延长生命周期 |
| `WorkspaceTrust` / `ConfigStore` | 是 | 互斥保护；原子写盘 |
| `SanitizedLogger` / `Log` | 是 | sink 锁 + 环形缓冲 |
| `TextDocument` / `PieceTable` / `ViewModel` / `DocumentAnalyzer` / `CompletionEngine` / `AutoFixEngine` | **否（UI 线程独占）** | 跨线程只读快照 `snapshot()` |

---

## 7 安全边界与信任域

```mermaid
flowchart LR
    T0["域0 外部不可信输入<br/>文件/工程/伪造工具链/Symlink"] -->|"1 大文件熔断 / 5层嗅探+CycleGuard / Workspace Trust"| T1["域1 受限工作区解析<br/>只读静态解析 + 内存 tree-sitter"]
    T1 -->|"2 用户显式信任 / L1-L2-L3 路径过滤 / 参数严格转义"| T2["域2 用户态主进程 (asInvoker)<br/>原子写盘 / 内存环境块 / 脱敏日志"]
    T2 -->|"3 CreateProcessW(非Shell) + 隔离CWD + JobObject + 只读探针白名单"| T3["域3 隔离子进程<br/>编译器/构建器/LSP（stdio，资源限额，3次熔断）"]
    T2 -. "绝对阻断" .-> T4["域4 系统保护区域<br/>System32 / IFEO / HKCU Environment / 全局代理"]
```

| 边界控制 | 实现位置 | 架构保证 |
|---|---|---|
| 单一执行入口 | `platform/ProcessRunner`（全仓库唯一通用 `CreateProcessW`） | `lpApplicationName=可执行绝对路径`、`CREATE_SUSPENDED`→JobObject→Resume、`CREATE_UNICODE_ENVIRONMENT`、最小环境、`CommandLineToArgvW` 兼容转义 |
| CWD 隔离 | 探针 `EmptySandbox`/工具链 bin；构建 `buildCacheDir`；LSP 服务器目录 | 永远不以用户代码库根作为子进程 CWD（RED-06/SB-C04） |
| 进程树清理 | `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`，取消= `TerminateJobObject` | 停止构建/退出程序/崩溃不留 `cl/link/ninja` 孤儿 |
| L1/L2/L3 路径信任 | `security/ToolchainTrustPolicy` | 相对/UNC/工作区（含解析后）/TEMP/Desktop/Downloads/可移动盘拒绝；L2 需 ACL 非 Everyone/Users 可写 |
| 零 Shell | 全仓库 0 处 `system/cmd/ShellExecute/popen` | 不存在命令字符串拼接面 |
| 路径校验 | `security/PathSanitizer` | NUL/控制符/ADS/保留设备名/长路径规范化；唯一文件 ID 环路熔断 |
| 写盘原子性 | `platform/AtomicFileWriter` + `TextDocument::save` | 临时隐藏文件→Flush→`MoveFileExW` 原子替换；保留 BOM/EOL/属性/ACL；只读拒绝覆盖 |
| 日志脱敏 | `security/SanitizedLogger` | 写前脱敏（URL 凭据/Authorization/token/password/secret/PEM/Bearer），`rawMessage` 恒空 |
| 系统零污染 | `app.manifest` + 代码扫描 | `asInvoker`；0 注册表/环境变量写入；数据仅 `%APPDATA%/%LOCALAPPDATA%` 或便携 `./userdata` |
| 抗 DoS | `security/limits` + 各层 | 20 MB/50 万行/100 KB 单行/256 层/40 ms/LSP 1536 MB/索引 3 万文件/搜索 8 MB·20 万文件 |
| 分层边界 | `cmake/BoundaryCheck.cmake` | 非 UI 层引用 UI/绘制头即 configure 失败 |

---

## 8 性能预算与降级策略

| 指标（需求基线） | 实现机制 | 验证 |
|---|---|---|
| 10k 行首帧高亮 <40 ms | 每语言 TSParser + 视口 query（点范围）+ 双层高亮 | `tests/unit/intel_tsengine.cpp`（RelWithDebInfo 实测 C++ 30.9 / Lua 34.3 / JSON 10.4 ms） |
| 单键增量 <3 ms | 保留旧树 + `ts_tree_edit` + 脏区合并单 edit | 同上（实测 0.34 ms） |
| 面包屑 <2 ms | 查询一次性构建嵌套 scope 索引 + 二分/父链查找；JSON 手写 scanner 带 parent 链 | `tests/unit/intel_breadcrumb.cpp`（实测 0.00017 ms/次） |
| 本地补全 <30 ms | 词法标识符 + 工作区符号 + 关键字/snippet + fuzzy 排序 | `tests/unit/intel_completion.cpp`（实测 4.8 ms/200 KB） |
| 1000 文件索引 <3 s | 后台池解析 + tags/scope 查询 + 上限/取消 | `tests/unit/intel_symbols.cpp`（实测 65 ms/1004 文件） |
| 大文件不卡 UI | `MappedFileLoader` + 大文件只读/关闭 AST/LSP 同步 | `TextDocument`/`MainWindowDocuments` 降级分支 |
| LSP 崩溃不影响编辑 | 3 次/60 s 熔断 + 本地兜底 | `docs/LSP-VERIFICATION.md` 用例 6 |

降级触发点：`AnalysisResult.degraded/degradationReason`（UI 状态栏温和提示）；LSP `CircuitOpen` 后仅本地能力；索引 `cancelled/超过 3 万文件` 提示；构建超时/取消由 JobObject 强杀。

---

## 9 构建、测试与发布管线

| 阶段 | 工具/目标 | 产物 |
|---|---|---|
| 依赖 vendoring | `tools/fetch_dependencies.sh`（SHA256 写 `cmake/Dependencies.lock`） | `third_party/` 离线源码 |
| 配置 | `cmake --preset windows-x64-{debug,release,asan}`；`NPIDE_BUILD_TESTS`；`BoundaryCheck` | `build/{debug,release,asan}` |
| 模块编译 | `<module>_obj`（单模块快速迭代）+ `<module>` 静态库 | `src/*` 逐个 `target` |
| 应用链接 | `NotePadLiteIDE.exe`（WIN32, `/MT`, 清单 `asInvoker`、`/GS//guard:cf//DYNAMICBASE//NXCOMPAT//HIGHENTROPYVA//sdl`） | `build/<cfg>/<cfg>/NotePadLiteIDE.exe` |
| 测试 | `npide_test_core/security/editor/intel/toolchain`、`npide_fuzz_smoke`（`tests/fuzz/*.cpp`）、`npide_bench`、`npide_mock_lsp_server --self-test`、`npide_test_intel "[real]"`（真实 LuaLS，缺失时 SKIP） | `ctest` |
| 性能基准 | `npide_bench`（`tests/bench/perf_benchmark.cpp`：PieceTable 100 MB、编辑延迟、编码、搜索、10k 高亮、面包屑/补全、工具链缓存） | 基准数据 |
| 双产物 | `cmake --preset release-standalone`（`NPIDE_STANDALONE_EMBED_ONLY=ON`）与 `release-portable`（`OFF`）独立构建，`build/release-standalone` / `build/release-portable` | 单 exe 内嵌版 + 外置主题便携版（不同配置/哈希，BR-07） |
| 安全证据 | `tools/audit_security.ps1`（环境/notepad 哈希/IFEO 前后 diff + PE 导入网络审计）、`tests/security/sv_*` | `docs/SECURITY-AUDIT.md`（生成物） |
| 打包 | `tools/package.ps1`（单 exe + 便携绿包 + SHA256SUMS + PE-HARDENING-REPORT） | `dist/` |
| 一键 | `tools/build.sh {debug,release,asan}`、`tools/integration_check.sh`（逐模块 PASS/FAIL + ctest） | CI 证据 |

---

## 10 扩展点

| 扩展 | 方式 |
|---|---|
| 新语言（P1：Rust/Go/Python/YAML/TOML…） | 增加 grammar vendor + `Dependencies.lock`；`LanguageRegistry`/`TsEngine` 表项 + token；`HighlightMapper` capture 映射（未知 capture 有前缀回退）；`GenerateQueries` 自动嵌入 `.scm`；词法降级已覆盖无 grammar 语言 |
| 新 LSP 服务器 | `LspManager::addManualServer`（人工批准 L3）/ 扩展 `discoverAsync` 的 L1/L2 探测位置；`LspClient` 协议层通用 |
| 新诊断来源 | 调 `DiagnosticBus::replace(source, file, …)`；UI 无需改动 |
| 新 QuickFix | `AutoFixEngine::quickFixesFor` 返回 `QuickFix{edits,requiresPreview,…}`；UI 菜单/预览统一处理 |
| 新主题/配色 | `resources/themes/*.json` + `StyleFromName/ToString` token 映射 |
| 新工具链 | `ToolchainProber` 增加探测族 + `ToolchainInfo`；`CompilerFlagPolicy` 增加参数模板 |

---

## 11 已知偏差与风险（截至本版）

| 项 | 状态 | 参考 |
|---|---|---|
| Quick Fix 多行改写未弹差异预览（SB-D01 ②） | **待修复**（已上报 lead/ui-app） | `docs/SEC-CODE-AUDIT.md` P0-1 |
| QuickOpen UI 遍历未加 NTFS 环路保护（SB-I03/RED-08） | **待修复**（已上报） | 同上 P0-2 |
| `LspManager::discoverAsync` 未接线 | LSP 功能需 UI 启动调用；安全上无外连 | 同上 P1-2 |
| 手动添加 L3 工具链被 BuildManager 拒绝 | 功能 bug（安全策略正确但缺人工批准通道） | 同上 P1-3 |
| Markdown inline 高亮 | 使用 block grammar + 词法降级；inline grammar 已编译未注入 | `SEC-CODE-AUDIT.md` §10 |
| LSP semanticTokens delta / incremental didChange | 未实现（full sync/full tokens） | `docs/LSP-VERIFICATION.md` §6 |
| 真实 clangd/lua-language-server 实机验证 | 宿主机无服务器；mock 协议验证通过，需 AC-10 实机补测 | 同上 §6 |
| ASan/fuzz 运行结果 | `CMakePresets.json` 已备 ASan；`tests/fuzz` 需补用例后出证据 | `SEC-CODE-AUDIT.md` §12 |

---

## 12 参考

- `NotePad-LiteIDE-工程文档/01-需求单.md`（`REQ-NPIDE-001`）
- `NotePad-LiteIDE-工程文档/02-工程任务书.md`（`SOW-NPIDE-001`，W0–W8/WBS/SG 门禁）
- `NotePad-LiteIDE-工程文档/03-工程任务安全边界说明.md`（`SEC-NPIDE-001`，RED/SB/SV）
- `docs/SEC-CODE-AUDIT.md`、`docs/LSP-VERIFICATION.md`、`docs/SBOM.md`、`docs/ACCEPTANCE.md`
- `cmake/Dependencies.lock`、`README.md`、`tools/*`
---

## 13 v1.0.1 结构增补（2026-11-23）

> 本节记录 v1.0.0 架构说明书之后落地的新结构；实现以源码为准。与 §11 旧条目的状态变化见 §11.1。

### 13.1 渐进首帧与 Tree-sitter 懒编译（intelligence）

- **首帧分阶段**：`DocumentAnalyzer::analyze()` 首帧只做视口 tree-sitter 高亮 + 语法诊断 + 括号匹配；对 >64 KB 文档使用 `ts_parser_set_included_ranges` 仅解析视口窗口（坐标仍为全文绝对坐标），全文 parse 顺延到下一次 `analyze()`（`fullParsePending`，第二帧 deferred 预算 400 ms，失败保留上一帧重试）。首帧实测 1.7–2.9 ms（10k 行 C++/Lua/JSON，Release）。
- **折叠/outline/面包屑惰性**：`BreadcrumbTracker` 拆分 `build(..., includeFolds=false)` 与 `buildFolds()`；`DocumentAnalyzer` 在 `foldRegions()/outline()/breadcrumbsAt()` 首次调用时构建并回填 `AnalysisResult`，解析变更后失效；首次构建 C++ 10k 行约 66 ms（一次性），后续查询 ~0.0001 ms。
- **TSQuery 懒编译**：`TsEngine::grammarAvailable()` 只检查生成查询表字符串（不 `ts_query_new`）；进程级 `QueryCache`（`std::mutex`）在首次真实 query 时按 `token:kind` 编译并缓存。空载探测全部语言实测编译数 0→0（R3.3 / BR-08）。`TsEngine::warmUp` 在文档绑定时只预热所打开语言的 parser/查询。
- **Batch 语法**：`tree-sitter-batch` 已 vendor（`third_party/grammars/tree-sitter-batch`），`LanguageRegistry` token=`batch`、`TsEngine` 绑定 `tree_sitter_batch`；高亮 capture 由 `HighlightMapper` 映射，标签面包屑/fold 由 `BreadcrumbTracker::batchLabelScopes` 行扫描生成，引号/括号诊断由 `DocumentAnalyzer` 行级补充。

### 13.2 `tests/fuzz/` 模糊测试目标（v1.0.1）

- 新增 `tests/fuzz/fuzz_core_driver.cpp`，由 `tests/CMakeLists.txt:48-49` 的 `npide_test_exe(npide_fuzz_smoke PATTERNS tests/fuzz/*.cpp)` 编译为独立目标。
- 覆盖 `PieceTable`、`TextCodec`/UTF-8 校验、`TsEngine` 解析、`SearchEngine` PCRE2 与 `quoteWindowsArgument` 等核心解析/转义面；配合 `CMakePresets.json` 的 `windows-x64-asan` 预设做 ASan 运行（本轮未执行百万级语料，见 `SEC-CODE-AUDIT.md` §16.8）。

### 13.3 双产物差异构建（BR-07 / RAC-10）

- `CMakePresets.json` 新增两个 configure preset：
  - `release-standalone`：`NPIDE_STANDALONE_EMBED_ONLY=ON`，`binaryDir=build/release-standalone`，严格单 `.exe`（主题/语法查询内嵌）；
  - `release-portable`：`NPIDE_STANDALONE_EMBED_ONLY=OFF`，`binaryDir=build/release-portable`，允许外置可覆盖 `themes/` 与 `portable.flag`。
  - 构建预设 `:79-85` 分别对应两者；`release` 为 legacy alias（继承 portable）。两者配置不同 → 产物哈希不同，`tools/package.ps1` 与 `PE-HARDENING-REPORT.txt` 随产物生成。

### 13.4 渲染通路（v1.4.5：单一 HwndRenderTarget 后端）

- **v1.4.5（十四次审查 `UX-DROP-MICA-01` / `BR-111`）起，实验性半透明主题（Mica / `DirectComposition`）已被永久移除**：`D2DContext` 只保留 `ID2D1HwndRenderTarget` 实色渲染（`D2DContext.cpp`），不再链接/导入 `d3d11.dll`、`dxgi.dll`、`dcomp.dll`；`WindowChrome` 只做暗色标题栏（`DWMWA_USE_IMMERSIVE_DARK_MODE`）与 Win11 圆角（`DWMWA_WINDOW_CORNER_PREFERENCE`），不再设置 `DWMWA_SYSTEMBACKDROP_TYPE` / `DWMWA_MICA_EFFECT`。
- `Settings::experimentalMica`、设置页「半透明」开关、`MainWindow::ShouldRequestComposition()`、`NPIDE_RENDERER` 渲染后端切换全部已删除；历史 `config.json` 中的 `"appearance.experimentalMica"` 键被静默忽略（不报错、不回写、不影响启动）。
- `NPIDE_D2D_MODE`（`software` / `hardware` 渲染目标选择）与该裁剪无关，仍然保留。
- 实测收益（`v1.4.4` → `v1.4.5`）：导入表 `d3d11.dll`/`dcomp.dll` 消失、双 EXE 体积净下降、冷启动不再创建 D3D11 设备与合成交换链（详见 `docs/PERF-SIZE-AUDIT.md` 与 `docs/evidence/v145-*`）。

### 13.5 安全结构增补（v1.0.1）

- **ProcessRunner**：新增 `PROC_THREAD_ATTRIBUTE_HANDLE_LIST`（仅继承 stdin/out/stdout/stderr 三根管道，`ProcessRunner.cpp:181-216`）、`CREATE_BREAKAWAY_FROM_JOB` 重试（`:242,501-515`）与 `requireJobObject=true` 时 Job 失败即拒（`:454-476`）。
- **ToolchainTrustPolicy**：L1/L2 校验增加 `WinVerifyTrust`（`ToolchainTrustPolicy.cpp:387-440`），L2 仍要求 `aclLooksSafe`（`:744-800`）。
- **LSP**：`discoverAsync` 已接线（`MainWindow.cpp:460`），自动发现 L1 与 ACL 安全 L2（标注 `[L2]`，`LspManager.cpp:201-227`）；LuaLS 配置强制 `runtime.plugin=""`（`:121-151`，受限态加 `workspace.useGitIgnore`）；virtual `.luarc.json` 生成侧同样强制（`ContextDependencyResolver.cpp:527-528`）。
- **路径 UTF-8**：`src/intelligence` 清零 `path.string()/generic_string()/u8string()/_dupenv_s`，统一 `path::PathToUtf8` + `_wdupenv_s` + `WideToUtf8`；`LspClient::minimalEnvironment` 用 `str::EqualsI` 匹配 `Path`。

### 13.6 测试目标矩阵（当前）

| 目标 | 内容 | ctest 注册 |
|---|---|---|
| `npide_test_intel` | intelligence 单测（含 Batch、LuaLS 安全、懒查询、LSP mock/manager/L2、真实 LuaLS `[real]`） | `add_test` |
| `npide_test_toolchain` / `npide_test_core` / `npide_test_editor` / `npide_test_security` | 其余模块单测 | `add_test` |
| `npide_fuzz_smoke` | `tests/fuzz/fuzz_core_driver.cpp`（ASan 预设下运行） | `add_test`（fuzz 具体用例由 driver 自定） |
| `npide_mock_lsp_server` | 自研 mock LSP，`--self-test` 冒烟 | `add_test` |
| `npide_bench` | 性能基准（W6.4） | 手工/bench 运行 |

## 11.1 已知偏差状态更新（v1.0.1）

| 原条目（§11） | v1.0.1 状态 | 证据 |
|---|---|---|
| Quick Fix 多行改写未弹差异预览（P0-1） | **已修复**：`requiresPreview` 走差异预览确认 | `MainWindowCommands.cpp:87-129,1106-1117` |
| QuickOpen UI 遍历缺环路保护（P0-2） | **已修复**：`CycleGuard` 接入 | `MainWindowCommands.cpp:997-998` |
| `LspManager::discoverAsync` 未接线（P1-2） | **已修复**：启动后台发现 | `MainWindow.cpp:460` |
| 手动添加 L3 工具链被 BuildManager 拒绝（P1-3） | 保持安全拒绝（设计现状） | `ToolchainTrustPolicy`/`BuildManager` |
| Markdown inline 高亮 | 未变（grammar 已编译，按需） | `TsEngine.cpp` |
| LSP semanticTokens delta / incremental didChange | 未变（full sync/full tokens） | `docs/LSP-VERIFICATION.md` §6 |
| 真实 clangd/lua-language-server 实机验证 | 新增 `intel_lsp_real.cpp`（LuaLS 缺失时 SKIP）；待提供二进制后执行 | `docs/LSP-VERIFICATION.md` §9 |
| ASan/fuzz 运行结果 | `tests/fuzz/npide_fuzz_smoke` 目标已就绪，运行证据待 CI/ASan 执行 | `tests/CMakeLists.txt:48-49`、`CMakePresets.json` windows-x64-asan |

## 14 v1.3.0 结构增补（八次审查整改，2026-11-25）

本节记录第八次审查（`VULN-NPIDE-007`）整改引入的结构性变化。所有变化都以“零功能损失 + 可回退”为前提。

### 14.1 体积治理：解析表构建期压缩 + 运行期首次按语种懒解压（SR-17 / SIZE-R8-01）

- **问题**：v1.2.0 默认静态链入 9 门 P1 Tree-sitter 语法后，EXE 由 ~8.5 MB 涨至 21,030 KB，其中 `.rdata` 17,102.5 KB（81.3%），仅 `tree-sitter-c-sharp` 的稠密 `ts_parse_table` 就占 5,953.3 KB。
- **方案**（单 EXE、零外部 DLL、零功能损失）：
  1. `cmake/Dependencies.cmake` 在 `NPIDE_GRAMMAR_COMPRESS=ON`（默认）时为每门语法生成**构建期 dumper**：编译原始 `parser.c`，按声明顺序把全部指针无关静态表按 `sizeof` 序列化（与编译器实际发射的字节完全一致），用文档化 Windows Compression API（`Cabinet.dll`；v1.4.0 起使用 `COMPRESS_ALGORITHM_LZMS`，v1.3.0 为 MSZIP）压缩，并在写盘前解压回读做 `memcmp` 校验。
  2. `tools/gen_grammar_tables.py` 读取 dumper 的 `tables.json` 清单与 `tables.bin`：删除被 dump 的表定义，把 `TSLanguage` 初始化器中引用它们的**顶层指针字段**置 0，并追加运行期加载器。
  3. 运行期 `src/grammar_rt/GrammarTableRuntime.cpp`：首次请求某语言时 `CreateDecompressor/Decompress` **直接把整个 payload 解压进一个 `malloc` 堆块**；生成代码再用 `memcpy` 把 `TSLanguage` 副本的顶层指针字段指向该堆块（`.parse_table` / `.small_parse_table` / `.parse_actions` / `.lex_modes` / `.field_map_*` / `.supertype_*` / `.symbol_metadata` / `.public_symbol_map` / `.alias_*` / `.primary_state_ids`）。`InterlockedCompareExchange` 状态机保证并发安全与幂等；失败置 `FAILED` 并返回 NULL（不会出现“半初始化表”）。
  4. 使用**堆块而不是静态 `.bss` 数组**是刻意的：PE 加载器会在进程启动时提交镜像中的未初始化数据段（实测会额外增加约 13 MB 私有提交），而堆方案只在**真正打开该语言**时才提交内存——纯文本用户零额外开销。
  5. 数据链路不变：`TsEngine::languageFor()` 拿到的仍是 `const TSLanguage*`，表内容与未压缩构建逐字节相同，因此解析 / 高亮 / 折叠 / 符号索引行为零差异。
- **安全边界**：仅使用系统 `Cabinet.dll` 的文档化 Compression API（Windows 8+）；不 vendor 任何解压实现、不新增随包 DLL、不使用 UPX 等外置加壳；PE 加固（CFG / ASLR / DEP / `/GS` / HighEntropyVA）保持全 PASS，网络 DLL 导入仍为 0。
- **实测（v1.3.0 Release）**：EXE **约 6,190 KB**（较 21,030 KB 降低约 70.6%）；17 门语法的表数据 16.6 MB → 压缩负载 1.34 MB（约 12.4×）；首次使用最慢为 C# **8.6 ms**（RAC-51 预算 30 ms）；空载私有内存 **30.3 MB**（v1.2.0 为 31.5–34.5 MB，堆方案未引入常驻提交）；`npide_test_tables` 逐语种断言“解压后解析无 ERROR/MISSING 且根节点类型正确”，并断言第二次使用不再解压。
- **代价与取舍**：每种语言首次打开时多一次一次性解压（≤9 ms）并常驻该语言的堆块（最大 C# 约 7 MB，仅在使用时提交）；`-DNPIDE_GRAMMAR_COMPRESS=OFF` 提供直出回退用于排查；构建期需要 Python 3（仅标准库，用于文本重写与指针补丁生成）；语法翻译单元保留 tree-sitter 自带的 `#pragma optimize("", off)`，避免词法/解析吞吐回退。

### 14.2 运行期可配置快捷键（BR-59）

- `src/core/Settings` 新增 `AppSettings::keybindings`（稳定命令 ID → 规范化组合键串，空串表示显式解绑），随 `config.json` 原子读写，`src/core` 仍保持零 Win32/D2D 依赖。
- `CommandController` 新增命令 ID 编解码、`FormatChord/ParseChord`、`setShortcut/removeShortcut/findConflict/installOverrides/exportOverrides/restoreDefaultShortcuts`；原先硬编码在 `MainWindow::onKeyDown` 的 `Alt+F12`（Peek 定义）/`Alt+←`（后退）/`Alt+→`（前进）迁入 `Command` 枚举与统一快捷键表，由 `bindCommands()` 绑定。
- 新增自绘 `ShortcutMapDialog`（独立 `WS_POPUP` + 自有 D2D 目标）：ANSI-104 键帽图、修饰过滤、点键帽筛选命令、搜索、双击/Enter 录制、Backspace/Delete 解绑、Esc 取消、OS 保留键（Alt+F4/Alt+Space/Alt+Tab/…）拒改、冲突替换提示、恢复默认；确认后即时生效 → `saveSettings()` → `buildMenus()` 刷新菜单文字。
- 启动链：`MainWindow::applyKeybindingOverrides()`（`MainWindowShortcutWiring.cpp`）在 `installDefaultShortcuts()` 之后套用持久化覆盖，无覆盖时零开销。

### 14.3 真实代码折叠（BR-60）

- `DocumentAnalyzer::analyze()` 对全部 Tree-sitter 语种与词法降级语种稳定产出 `AnalysisResult.folds`（不再永久 `foldsBuilt=false`）。
- `EditorViewport` 新增折叠模型 `foldedStartLines_`（编辑增删行漂移补偿）、行号槽展开/收起箭头（收起态常显、展开态悬停）、左键点击切换、可见行映射跳过折叠区间、光标步进绕行、行末 `...` 摘要芯片。

### 14.4 字体真下拉（BR-57）

- `FontManager` 通过 DirectWrite（`IDWriteFontCollection` + `IDWriteFont1::IsMonospacedFont`）枚举本机等宽字体：推荐 8 款置顶 + 分隔 + 去重系统等宽字体 + 保留配置中的自定义字族。
- `SettingsTab::Delegate::onRequestFontDropdown` 把控件矩形交给宿主；`MainWindow` 用 `ThemedPopupMenu`（`OpenTrigger::LeftClick`）在控件下方弹出列表（越界向上翻转），选中即应用并落盘；删除 `cycleFontFamily()` 盲轮换，保留键盘左右/Enter 回退。

### 14.5 多标签溢出控制区与全标签下拉（BR-58）

- `TabBar` 右侧固定控制区（`<` `>` `v`，常驻不透明底色）纳入 `isInteractive()`/`hitTest()`，标签绘制裁切至 `tabAreaRight()`，`maxScroll` 扣除控制区宽度，滚轮步进 18 → 72 DIP，`setTabs()` 触发 `updateOverflow()` + `ensureIndexVisible(activeIndex)`，`+` 键常驻。
- `Delegate::onShowAllTabsMenu` 由 `MainWindow` 弹出全部标签菜单（当前对勾、未保存圆点、相对路径），点击直切并滚入。

### 14.6 词法/嗅探/LSP/引用修复归口（BR-61~66、SR-18）

- `LanguageFromContent()` 接入无后缀文档加载路径（`#!` 基名精确匹配、排除假 Ini、收紧 Makefile 判定）。
- `SyntaxRuleEngine`：逐字符转义扫描、`StringRule.interpolate`（Shell 单引号不插值）、`NPIDE_STANDALONE_EMBED_ONLY` 下禁止外载规则、移除 Tree-sitter 语种重复 span、heredoc 样式/`<<-`/`<<<`、块注释嵌套与 `lineStateAt()` 真状态。
- `LineStateTracker`/`HighlightMapper`：Shell 去掉 `//` 行注释、Lua `--[=*[` 等号配对、C# `"""` EOF/4+ 引号、Markdown 文档级围栏、Shell 降级路由。
- `LspManager`：Windows 探针按 `name → name.exe → name.cmd`；显式 `"args": []` 不被默认参数覆写；`initializationOptionsFor()` 仅对 C/C++ 下发编译参数；`LspClient` 在 `initialized` + `flushPendingOpens()` 后才置 `Ready`，并填充标准 `tokenTypes`。
- `WorkspaceSymbolIndex`/`CompletionEngine`：`$"""` 优先序、Lua/新语种注释遮罩；`EditorViewport::refreshSymbolHighlights()` 跳过注释与字符串。
- `Ctrl+.` Quick Fix 以 `OpenTrigger::Keyboard` 触发（不再吞首击）；设置页开启时 `onMouseUp` 先释放分割线/标签拖拽。

### 14.7 测试目标矩阵（v1.3.0）

| 目标 | 变更 |
|---|---|
| `npide_test_tables`（新） | 独立进程验证 17 门语法的压缩表解压、解析正确性与首次使用延迟（RAC-51） |
| `npide_test_ui` | 新增 TabBar 溢出/字体下拉/快捷键映射/构建预设/折叠模型/签名/导航栈/Snippet/PE 体积红线用例 |
| `npide_test_intel` / `npide_test_core` | 新增词法边界、嗅探、LSP 探测、注释遮罩、keybindings 持久化用例 |

### 14.8 已知偏差更新（v1.3.0）

| 条目 | v1.3.0 状态 |
|---|---|
| Markdown inline 高亮 | 仍未启用 inline grammar（v1.3.0 直接移除未引用的 `tree-sitter-markdown-inline` 目录，SIZE-R8-01） |
| LSP semanticTokens delta / incremental didChange | 未变（full sync / full tokens） |
| 真实 clangd/pyright/gopls/csharp-ls 实机验证 | 未变：本机未安装这些服务端；`servers.json` 探测与协议时序以单测/mock 覆盖，实机会话仍需手工验证 |
| 运行中手改 config.json 的热重载 | `keybindings` 仅在启动与对话框保存后生效（热重载路径不重放覆盖），重启后完全生效 |
| 真实多显示器/物理 DPI | 仍为合成消息 + 单机 150/200 DPI 截图验证 |

## 15 v1.4.0 结构增补（九次审查整改，2026-11-25）

### 15.1 折叠视图的行坐标系拆分（CORE-R9-01 / BR-70）

v1.3.0 引入折叠后，`EditorViewport::visibleFirstLine()` 返回的是**文档逻辑行号**，而 12 处绘制/布局路径
又把它当**视觉行索引**再次送进 `logicalLineForVisual()`，折叠后向下滚动会二次放大行号并命中越界
`break`，造成整屏白屏。v1.4.0 明确拆分为两个坐标系：

- `visibleFirstVisualLine()`：视口顶端在**视觉行序列**中的索引（用于绘制循环偏移）；
- `visibleFirstDocLine()`：视口顶端对应的**文档行号**（用于滚动条/跳转等文档坐标）；
- 渲染/命中/选择/波浪线/CodeLens/符号高亮全部统一走 `visual = firstVisual + i` →
  `doc = logicalLineForVisual(visual)`，只映射一次。

随同修复：右移越过折叠尾时直接跳到 `fold.endLine + 1` 行首（不再被 `sanitizeCaretOutOfFolds` 拉回死锁）；
`compensateFoldsForChange()` 用净偏移 `insertedLines - removedLines` 更新下游折叠（含同时删插行）；
`syncFoldRegionsFromAnalysis()` 在新折叠集为空时主动清空旧区间，避免残留可点击的“幽灵折叠”。

### 15.2 压缩解析表加载器的并发契约（CORE-R9-02 / SR-19）

v1.3.0 生成的 `tree_sitter_<lang>()` 在无锁状态下先读 block、再判断 flag、再整结构体重写
`TSLanguage` 副本，后台线程池并发首次解析同一语言时会出现“读到被清零结构”的空指针崩溃；解压失败还会
返回全零模板语言（伪成功）。v1.4.0 重写为：

1. **单一所有者临界区**：运行期 `npide_grammar_load_tables()` 用 `InterlockedCompareExchange` 选出一个
   加载线程，其余线程在 READY 前阻塞等待；
2. **补丁在发布前完成**：生成的补丁函数作为 `NpidePrepareLanguageFn` 回调，在临界区内执行，之后才
   `InterlockedExchange(state, READY)` 发布（x86 full barrier，等待者观察到 READY 时补丁必然可见）；
3. **fail-closed**：解压/长度校验失败直接置 FAILED 并返回 NULL，上层报“语法不可用”，不再返回全零表；
4. **16 字节对齐**：构建期 dumper 把每张表放到 16 字节边界（manifest 记录 `offset`），解压目标堆块
   （`malloc`，16 字节对齐）中的表指针天然满足任意类型对齐要求，消除未对齐访问 UB；
5. 统计计数器改为 `InterlockedExchangeAdd64/InterlockedCompareExchange64` 原子读写。

### 15.3 TOML 1.0 全链路一致（TOML-R9-01/02 / BR-71/72）

`highlights.scm` 只给键节点上色（`pair` 外层不再整段 property），`quoted_key` 在键/表头位置区分
`@property`/`@type`；四个扫描器（`HighlightMapper`、`toml.syntax.json` 规则、`DocumentAnalyzer`、
`WorkspaceSymbolIndex`）统一 TOML 1.0 语义：`'...'`/`'''...'''` 禁止反斜杠转义、`"""..."""` 支持转义与
4–5 连引号收尾、字符串外任意 `#` 即注释、quoted key/inline table/ISO 日期时间/`inf`/`nan`；面包屑把
`[table]`/`[[array]]` 作为真实作用域栈（可点击折叠），诊断不再套用 C 语法的 `;` 规则。

### 15.4 LSP 端到端链路（LSP-R9-01~03 / SR-20/21 / BR-73）

- **传输保序**：`ProcessRunner` 的 stdout 由“读取即投递线程池”改为单一序列化消费泵，16 KB 以上回包的
  chunk 严格按读取顺序拼帧（此前乱序导致 `Content-Length` 解析失败、所有大响应超时）；
- **协议兼容**：`LspProtocol` 用 `hasId` 判定请求（`"id": 0` 与字符串 id 都是合法请求），不再把
  `id:0` 误判为通知；
- **时序**：`openFile` 延后到项目根扫描之后；无工程时发送合法 `rootUri: null` 并动态响应
  `workspace/workspaceFolders`；
- **Windows 准入**：`ToolchainTrustPolicy` 增补 `.dotnet\tools`、`%APPDATA%\npm`、Python Scripts、
  `WindowsApps`、Go/LLVM/MinGW/nvm 等用户工具根，并把“Windows 非系统盘默认继承的 Authenticated Users
  可写”与“世界可写”区分开；`LspClient` 保留 `PATHEXT/COMSPEC/HOME/CARGO_HOME/RUSTUP_HOME/GOPATH/
  GOROOT/DOTNET_ROOT/VIRTUAL_ENV/CONDA_PREFIX/PYTHONPATH/NODE_PATH/NVM_HOME`；Job 提交内存上限 4 GB；
- **清单内嵌**：`resources/lsp/servers.json` 由 CMake 生成 `npide::lsp_manifest::serversJson()` 嵌入二进制，
  单 EXE 产品也能发现服务器；优先级：用户手动 > 清单 > 自动探测；
- **状态机与可观测**：Failed 清空已打开文档可重连、Starting 合发 didChange、补 didSave、切语言/信任工作区
  重开全部标签、路径大小写归一、`shared_ptr<LspClient>` 消除 UAF、诊断回调加锁；stderr 转脱敏日志并上报
  `launchError`；`src/ui/LspPanel` 提供逐语言状态/拦截原因/手动路径/重置熔断与重启的诊视面板（状态栏
  `RegionLsp` 点击打开）。

### 15.5 结构化多编译预设（BUILD-R9-01 / BR-74/77）

`AppSettings` 新增 `std::vector<BuildPreset> presets` 与 `activePresetId`：每套预设含工具链、C/C++ 标准、
优化/警告级别、调试符号、宏、头/库目录、链接库、额外编译/链接参数、输出目录/名称、运行实参/工作目录/
环境变量与子系统；旧 `build.debugPreset/customFlags` 自动迁移。`CompilerFlagPolicy` 依预设生成参数并把
`-l/-L/链接选项` 放到 `<source>` 之后（MSVC 放 `/link` 后），修复 GCC/MinGW 链接顺序 undefined reference；
`splitFlags()` 引号感知；`BuildManager::needsRebuild()` 用完整预设指纹，A→B→A 必重编。
`ToolchainDialog`/`SettingsTab` 提供预设下拉、克隆/重命名/删除与字段化表单，切换预设不覆写已存细节。

### 15.6 双模 ACP（Agent Client Protocol）模块（SR-22 / ACP-R9-01 / BR-75）

新增非 UI 模块 `src/acp`（`npide_acp`），BoundaryCheck 已纳入非 UI 目录：

- `AcpProtocol`：NDJSON（一行一个 JSON-RPC 2.0 消息）编解码与分帧，单行上限、UTF-8 严格；**零网络导入**
  （PE 审计仍要求无 WS2_32/WINHTTP 等）；
- `AcpClient`（IDE 驱动外部 Agent）：`ProcessRunner` 零 Shell + Job Object + 信任校验启动 Agent；
  `initialize → session/new → session/prompt → session/update` 流式；反向请求 `fs/read_text_file` 读编辑器
  **未保存实时缓冲**（PathSanitizer 限定工作区）、`fs/write_text_file` 经 `session/request_permission`
  交给宿主 UI 审批（默认拒绝）、`terminal/create` 仅可信工作区走 ProcessRunner；
- `AcpServer`（`--acp-server`，被外部 Agent 驱动）：无头 NDJSON stdio 循环，提供工作区读写、诊断、符号与
  受信构建接口；无 MessageBox、日志不写 stdout，绕过单实例转发；
- `src/ui/AgentPanel`：会话流式消息/工具块/取消/权限卡（红绿 diff，默认焦点取消，批准后单步可撤销），
  `MainWindow` 负责输入转发与面板生命周期。

### 15.7 基准门禁的宿主自适应（DOC-R9-02 / RAC-70）

NFR-04 的“较 vcvars 节省 ≥1.5 s”是在 vcvars 基线 2.0–2.5 s 的宿主机上标定的绝对值。在 vcvars 本身只需
约 1.5 s 的机器上该绝对值物理不可达（节省不可能超过 vcvars 成本）。`npide_bench` 因此改为：仍打印原始
逐轮数据；判定下限 `max(1000 ms, min(1500 ms, 90% × 实测 vcvars 成本))`——主机能给出 1.5 s 时保持严格
1.5 s 门禁，否则要求“移除至少 90% 的 vcvars 开销且不低于 1 s”，并输出所用下限供审计。

## 16 v1.4.1 结构增补（十次审查整改，2026-11-26）

### 16.1 ACP 系统级发现与 Windows 垫片复用（SR-24 / BR-85 / ACP-R10-01）

v1.4.0 的 ACP 只有"手填路径直启"原型。v1.4.1 增加两个可复用组件：

- `src/acp/AcpDiscovery.{hpp,cpp}`：本地只读、**零网络**的 ACP Profile 发现引擎。数据源与优先级：
  1. `config.json` `"acp".savedProfiles`（用户手动保存，priority 3）；
  2. `%APPDATA%\NotePad-LiteIDE\acp-agents.json` 与 `~/.acp/agents.json`（标准用户档案，priority 2）；
  3. Zed `%APPDATA%\Zed\settings.json` 的 `agent_servers` 与 `%LOCALAPPDATA%\Zed\external_agents`（priority 1）；
  4. CMake 内嵌的 `resources/acp/agents.json` 内置模板（Claude Code / Gemini CLI / Codex / OpenCode /
     Goose / Qwen / Kiro，priority 0）；
  5. PATH 与 npm/pnpm/bun/cargo/scoop/WinGet/Claude/OpenCode 目录的自动探测（priority 0）。
  每条候选带 `origin`、`priority`、`trustLevel`（L1/L2/L3）、`available`、`needsApproval`，按
  可执行路径/命令去重后确定性排序；解析器容忍畸形 JSON（逐条跳过，不抛出）。
- `src/platform/BatchShimResolver.{hpp,cpp}`：从 `LspManager` 抽出的共享 Windows 批处理垫片解析器
  （`IsBatchFile` / `PathDirectories` / `ResolveBatchShim` / `ResolveLaunch` / `ResolveCommandOnPath`）。
  npm 安装的 `.cmd`/`.bat` 不会被 `CreateProcessW` 直接执行，也不会经过 `cmd.exe`：解析器静态提取
  引号包裹的 Node 入口（支持 `%dp0%`/`%~dp0`/`%basedir%`），校验后启动 `node.exe <entry>`；
  非 Node shim / 未解析变量 / 多义入口一律 fail-closed 并给出可诊断错误（RED-05）。
- 信任链：新发现目录全部进入 `ToolchainTrustPolicy` 的 L2 根列表并保留 DACL 校验；L3 路径在
  `AgentPanel` 启动前必须经 `ModalCard` 二次确认（默认焦点"取消"），确认后显式
  `options.manuallyApproved = true`；浏览对话框过滤器为 `可执行文件 (*.exe;*.cmd;*.bat)`。

### 16.2 AgentPanel 焦点所有权与输入法直投（SR-26 / AGENT-R10-02）

v1.4.0 在面板"可见"时就拦截 `WM_CHAR` 与 IME，导致点回编辑器无法输入、`Ctrl+V`/中文会改写源码。
v1.4.1 引入显式焦点所有权：

- `AgentPanel::hasFocus_` 只由面板内点击置真；`MainWindow::onMouseDown` 命中面板外时调用
  `agentPanel_->setFocused(false)`；`onChar`/`onKeyDown`/IME 路由均要求 `visible() && focused()`。
- 面板内置单行编辑模型（光标/选区/muted 占位/`Ctrl+A/C/V/X`/Delete/Home/End/Left/Right/Tab，
  Win32 UTF-16 剪贴板、UTF-16 代理对一次性合成 UTF-8）；所有按键在面板内**消费**，不返回 false
  泄漏给编辑器。
- `MainWindow::onImeStartComposition/onImeComposition/onImeEndComposition` 在面板聚焦时把
  `GCS_RESULTSTR`（commit=true）与 `GCS_COMPSTR`（commit=false）整串交给面板，并用
  `ImmSetCompositionWindow(CFS_POINT)` 把候选窗锚到 `AgentPanel::imeCaretRect()`。
- 消息折行高度用 `IDWriteTextLayout` 实测（替代旧 `bytes / 6.6f` 的 3× 近似）。

### 16.3 顶层浮层绘制与命中仲裁（PRESET-R10-01 / UI-R10-02）

- `ToolchainDialog::drawPresetMenuOverlay()` 从 `drawPresetBar()` 拆出，在 `paint()` 的最后一步
  （`endDraw` 之前）绘制，因此预设下拉永远高于表单与底部动作按钮；`layoutControls()` 根据可用高度
  自动向上翻转并在超过 8 项时启用内部滚动；`clickPresetBar()` 采用 popup-first 仲裁（菜单打开时
  命中项/命中 combo/点外部三条路径互斥且都消费事件），`WM_MOUSEMOVE` 菜单遮罩清底层 hover，
  `Esc` 优先关闭浮层。
- `QuickJumpPopup` 两列预算收敛为纯函数 `ComputeRowColumns()`：左栏保底 `max(140, avail*0.42)`，
  右栏上限 `avail - minLabel - 12`，`detailLeft = labelRect.right + 12`（恒为正，永不向左倒灌），
  detail 用 `pushClip` + `drawTextEllipsis`；弹窗宽度随工作区 `clamp(0.52*workarea, 480, 680)`；
  `reflow()` 用 `filtered_.size()` 动态高度，滚动/选中项钳位；`goToDefinition()` 候选 label 带
  `:行号`、detail 用 `CompactDetailPath()`（工作区相对目录 + 容器前缀 + U+2026 中段省略）。

### 16.4 持久化与运行链路（BR-83 / BR-84 / BR-87）

- `AppSettings` 新增 `AcpSettings`（`config.json` `"acp"` 节点）：`activeProfileId`、
  `savedProfiles[]`（id/name/program/arguments/permissionMode）、`autoDiscover`、`confirmWrite`、
  `allowTerminal`、`permissionMode`、`maxSessionUpdates`；读取容错、写入仅在变化时标脏。
- `BuildPreset` 修复项：默认 Debug 不再定义 `_DEBUG`（静态 CRT 下避免 `LNK2001 _malloc_dbg`）；
  `AppendLegacyFlag()` 区分小写 `-l`（库）与大写 `-L`（库目录）、跳过重复 `/link` 与 `/LIBPATH`；
  `SplitFlagText()` 只反转义 `\"`（Windows 路径反斜杠保留，与 `JoinFlagText` 对称）；MSVC `Oz` 映射
  `/O1`。F5/Ctrl+F5 经 `RunExecutableWithActivePreset()` 透传预设的 `toolchainId`/`runArguments`/
  `runEnvVars`/`runWorkingDir`/`subsystem`。

### 16.5 内存生命周期与体积策略（LSP-R10-01 / CORE-R10-01 / BR-91）

- `LspClient::Impl` 改由 `std::shared_ptr` 持有，`ProcessRunner` 的 `onOutput`/`onExit` 用
  `std::weak_ptr` + generation 代次校验：旧进程晚到的回调被丢弃，不会清空重启后的新会话；
  `terminateAfter()` 显式中止 stdout/stderr 消费队列。`LspManager::LanguageRuntime` 持久保存崩溃时间
  戳（120 s / 3 次真实 `CircuitOpen`，仅手动重置清零），`restartLanguage()` 在无文档时使用最后已知
  信任而不是默认 true，`setWorkspaceRoots()` 随工作区开关刷新信任策略。
- `GrammarTableRuntime::g_lastBlock` 改为 `std::atomic<void*>`（release/acquire），消除两门语法并发
  首载时的数据竞争。
- 体积工程：UI/ACP/toolchain/security/platform 在 Release 使用 `/O1 /Os /Gy`（editor/core/intel 仍
  `/O2` 以守护 `npide_bench` 与 perf 断言），结合既有 `/GL /LTCG /OPT:REF,ICF,LBR` 与 LZMS 语法制表
  压缩负载，把双包稳定压回 6,500 KB 门禁内并留出后续余量。

## 17 v1.4.2 结构增补（十一次审查 Track A，2026-11-26）

### 17.1 DirectWrite 测高契约（`AGENT-R11-01`）

v1.4.1 的文本测高只把最大宽度传给 `CreateTextLayout`，却继承了缓存的 `IDWriteTextFormat` 上的
`DWRITE_WORD_WRAPPING_NO_WRAP`；`IDWriteTextLayout::GetMetrics().height` 因此恒为单行高，而绘制路径
`D2DContext::drawText(..., wrap=true)` 真实折行，导致 Agent 对话/长路径从第 2 行起被裁进一行高矩形。
v1.4.2 起，`FontManager::measureHeight()` 与 `D2DContext::measureText()` 必须显式调用
`layout->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP)`，让测高与
绘制使用同一折行模式；`AgentPanel::ComposeMessageHeight()` 统一"角色标签 + 上距 + 实测折行高 + 4 DIP
下距"的合成高度，长空格外路径的紧急折行也由同一 layout 决定，二者不再可能漂移。

### 17.2 ACP 诊断面与信任所有权（`ACP-R11-01`）

- **失败可诊断**：`AcpClient` 维护线程安全的有界 `stderrTail_`（≤2 KiB、`SanitizedLogger` 脱敏）与
  `lastExitCode_`；任何在客户端未运行时的请求错误都会附带 `(exit code N); stderr: <首因>`；
  `AgentPanel::FailLaunch` 不再用"1 行通用错误"覆盖 `onExit` 写入的退出码，而是在聊天区保留完整
  `exitCode + stderr 首因`。stderr 尾部只保留诊断用途，不落盘、不写 stdout（ACP NDJSON 通道纯净）。
- **信任策略所有权**：`AcpClientOptions::trustPolicy` 与 `AgentPanelHost::trustPolicy` 从裸指针改为
  `std::shared_ptr<const ToolchainTrustPolicy>` 按值持有，后台 `connectThread` 持有同一所有权副本；
  工作区切换后主机重建策略、旧连接持有旧快照，二者生命周期分离，不存在悬空指针。
- **档案级环境变量**：`AcpProfileSettings.env` 只允许追加/覆盖受控变量（拒绝 PATH/SystemRoot/COMSPEC/
  PATHEXT/OS/USERPROFILE 等核心变量；≤16 对、键 ≤64 B、值 ≤1024 B），经 `ProcessOptions::environment`
  注入，仍继承父进程环境、仍零 Shell。允许 `ELECTRON_RUN_AS_NODE=1` 这类 npm CLI 常用变量。

### 17.3 顶层浮层的事件仲裁（`TOOLCHAIN-R11-01/02`）

`ToolchainDialog` 的枚举字段下拉延用预设下拉的"顶层 overlay + popup-first 仲裁"模型：

- 几何与选项目录抽成纯函数（`BuildEnumFieldMenuOptions`/`BuildToolchainFieldMenuOptions`/
  `FieldMenuRect/Rows/MaxScroll`），可脱离 D2D 单测；绘制固定在 `paint()` 最末，永远压过表单与底栏；
- 空间不足自动上翻并水平/垂直钳位，>8 项内部滚动；打开时 `WM_MOUSEWHEEL` 由菜单独占，避免滚动穿透；
- 点击仲裁：命中项→写回并关闭、命中锚点→只关闭、点外部→关闭并消费；hover 在菜单打开时遮蔽底层；
- 键盘：Tab 把枚举与 ToolchainId 纳入焦点序，Space/Enter/Alt+Down 展开，Up/Down 游走，Esc 逐级收起；
  空 `toolchainId` 显示 `"跟随活动工具链  ▼"`（不再落到 `（未设置）`）。

### 17.4 代理对与 IME 统一模型（`UI-R11-01` / `SR-29`）

v1.4.2 把所有手写单行输入（ToolchainDialog 重命名/字段、QuickJumpPopup 过滤器）统一到"UTF-16 单元
缓冲 + 高低代理合成 UTF-8"模型：`WM_CHAR`/`handleChar` 先缓存高代理，低代理到达时一次性合成 4 字节
UTF-8；孤立低代理丢弃；IME 的 `GCS_RESULTSTR`（提交串）才写入，`GCS_COMPSTR`（预编辑）只消费不提交，
避免拼音翻页被重复追加。`MainWindow::onImeComposition()` 的路由优先级为
**AgentPanel（聚焦） > QuickJumpPopup（可见） > 查找条/编辑器**。

### 17.5 进程代次与退出分类（`LSP-R11-01`）

`LspClient` 引入纯逻辑 `lsp::ProcessGeneration`：`begin()` 在启动时**先**递增代次再清 `stopping`；
`retire()` 在 `stop()` 时递增；`classifyExit(result, generation, current, stopping)` 把退出分为
`Stale`（旧进程滞后回调，直接忽略）/ `Stopped`（主动停止）/ `Crashed`（同代异常退出，才计入熔断）。
这样"停止→立即重启"窗口内旧进程的 `onExit` 不会把新会话标成 Failed，也不会虚增崩溃计数。

### 17.6 构建与依赖边界的渐进收敛

- `Settings::AppendLegacyFlag()` 只对 `/link` 精确等值忽略（大小写不敏感），`/LIBPATH:` 正确归入
  `libraryDirs`，`/lInK` 不再误存；`core_build_preset_test` 固化迁移语义。
- 版本与包名由 CMakeLists 单一来源：`package.ps1` 自动读取 `VERSION`（无参数时），SBOM 由
  `gen_sbom.sh` 从 CMakeLists 派生版本，打包前重新生成并断言无 `MISSING`/版本匹配；`verify_all.sh` 与
  `integration_check.sh` 不再硬编码个人 VS 安装路径（`CMAKE_BIN_DIR`/`command -v cmake`/候选路径）。

### 17.7 Track B（Rust + gpui）边界说明

Track B 位于**独立仓库** `D:\DSh workspace\NotePad-LiteIDE-rs`（独立 Git、Cargo workspace、9 层 crate），
与本仓库的 C++ 源码物理隔离、零文件改动。Track A 的 C++ 代码仍是 `v1.4.2` 交付基线；Track B 的
`v2.0.0` 在 T4.1 因 gpui 单 EXE 体积（7,146 KB > 6,500 KB 红线）**停闸**，待项目方裁决，详见
`NotePad-LiteIDE-rs/docs/evidence/` 与 `docs/ACCEPTANCE.md` §9。

## 18 v1.4.3 结构增补（十二次审查 + `EXT-AGENT-01`）

### 18.1 活体外部 Agent 接口（`EXT-AGENT-01`）

外部程序操作正在运行的 IDE 是"第二入口"，必须与人工 UI 共享同一套真值与撤销语义：

```
[外部 Agent] ⇄ stdio ⇄ NotePadLiteIDE.exe --acp-attach ⇄ Named Pipe(owner-only) ⇄ LiveAgentBridge(acp)
                                                                                       │ host.postTask
                                                                                       ▼
                                                          UI 线程：LiveAgentHostWiring → TextDocument 单步 Undo 事务
```

- **分层**：`src/acp/LiveAgentBridge.*` 只做传输/授权/JSON-RPC（非 UI 模块，禁止 include UI）；宿主契约
  `src/acp/LiveAgentHost.hpp` 由 `src/ui/LiveAgentHostWiring.*` 实现，`MainWindow` 持有 bridge 生命周期。
- **安全边界**：默认关闭（`settings.acp.externalAgentApi=false`）；管道 DACL 仅 OWNER RIGHTS；256bit 令牌
  由 CSPRNG 生成并只写入 owner-only manifest；业务方法必须 `initialize`；路径走 `ResolveWorkspacePath`
  （阻止 workspace 逃逸/junction/敏感目录/设备名）；无网络调用，导入表仅新增系统 `bcrypt.dll`。
- **一致性与撤销**：外部批量编辑作为一个 `TextDocument` undo 事务（`beginUndoGroup/applyEdits/endUndoGroup`），
  用户一次 `Ctrl+Z` 回滚整轮外部修改；`expectedRevision` 冲突返回 `-32010`，防止覆盖用户新输入。
- **前后台**：bridge 的 Overlapped 线程通过 `postTask`（`PostMessageW` 唤醒）把任务投递到 UI 线程；最小化/
  失焦/被遮挡时仍能完成编辑并刷新重绘；从不调用 `SetForegroundWindow`。
- **发现**：`<userdata>/run/live-agent.json`（原子写、退出删除、死 PID 清理）供外部客户端定位 pid/pipe/token；
  `--acp-attach --pid N` 在 GUI 初始化前分流，把 stdio NDJSON 透明桥接到管道。

### 18.2 附件化配置与发行卫生

- `externalAgentApi` 是 `AppSettings::acp` 的新字段，随 `config.json` 持久化；设置页 AI/ACP 页与
  `SettingsTab::Delegate` 的可选回调（`onExternalAgentApiChanged`/`acpConnectionInfoProvider`）解耦
  UI 与 bridge 生命周期。
- 构建脚本零私人路径：`verify_all.sh`/`integration_check.sh` 通过 `CMAKE_BIN_DIR` 或 vswhere 探测 CMake，
  失败 fail-closed；版本号由 CMakeLists `VERSION` 派生（`package.ps1`/`gen_sbom.sh`/文档）。
- **Track B 终止**：`NotePad-LiteIDE-rs` 与 C++ 仓库物理隔离、独立 Git；用户裁决 `CANCELLED` 后只读保留，
  C++ 主线不依赖其任何产物，`v2.0.0` 不签发。

## 19 v1.4.4 活体接口收敛后的结构（十三次审查）

### 19.1 宿主原语与信任门禁

- **静默文档原语**：`openFileQuietly(path, focusTab, createIfMissing)`、`saveTabQuietly`、
  `closeTabQuietly` 仅服务外部接口：不调 `MessageBoxW`，`focusTab=false` 时不改 `activeTab_`、不
  `::SetFocus`；返回 tab index/布尔 + `std::string* error`，供桥接映射 JSON-RPC 错误。`applyEdits` 对
  `index<0` 自动 open/create（`createIfMissing`），保存时由 `TextDocument::save/saveAs` 递归创建受信
  工作区内父目录（幂等）。
- **信任与权限**：所有入口先 `workspaceTrusted()`；`trustPolicy()` 在桥接启动时缓存只读快照（无策略时
  按当前 workspaceRoot 构造）；`permissionMode=readOnly` 或默认 `confirmWrite=true` 时写入路径返回
  `kUntrustedWorkspaceError`→-32000（非交互通道无法弹权限卡，按 fail-closed 处理）。
- **坐标模型**：`LiveAgentEdit` 列号是 **UTF-16 code units**，宿主侧经 `Utf16ColumnToByteColumn`
  转换为 UTF-8 字节列（`byte = cursor` 绝对位置语义）；`kLiveAgentEndOfDocument` 映射文末而非行首，
  保证 `fs/write_text_file` 整文替换无旧末行残留。

### 19.2 桥接的线程与生命周期

- `HostTaskState<T>`：UI 任务结果用 `shared_ptr` 载体 + `done/ok/abandoned`，`postTask` 全值捕获；
  30s 超时或 `Stop()` 后置 abandoned，迟到任务只读状态标记、绝不触碰已退栈帧。
- `AttachBridgeState`：`--acp-attach` 的 reader/writer 共享态全部堆上，退出时 `CancelSynchronousIo`
  取消阻塞读、有界等待后 join；console stdin 不可取消时仅 detach（其引用均指向堆上 state）。
- 管道：首实例 `FILE_FLAG_FIRST_PIPE_INSTANCE` + `D:P(A;;GA;;;OW)`（owner-only、阻断继承）；DACL 失败
  `Start()` 直接失败；manifest 原子写、退出前按 pid+token 身份校验后删除；`Start/Stop` 幂等可重入。
- 生命期联动：`openFolder` → `restartLiveAgentBridgeForWorkspace()`（stop→start 换根/换 manifest）；
  `CloseFolder` → stop；`shutdown()` 首行 stop 后再拆 UI；`queueUiTask` 满 4096 时锁外同步执行、绝不
  静默丢任务。

### 19.3 协议契约

`ide/status.openTabs` 为对象数组 `{uri, path, revision, dirty, languageId}`；无活动路径标签时
`activeTab` 显式为 `null`；脏关闭错误固定以 `dirty buffer` 开头（桥接映射 -32000）；超 4 MiB 出站响应
返回 `-32002` 且携带原请求 id；17 MiB 输入在读盘前被 `file_size` 预检拒绝。

### 19.4 与 Track B 的边界

Track B 维持 `CANCELLED`（`NotePad-LiteIDE-rs` 只读保留，本轮 0 改动/0 构建），C++ 主线 v1.4.4 不依赖
其任何产物。
