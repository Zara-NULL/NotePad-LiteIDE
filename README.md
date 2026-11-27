# NotePad-LiteIDE（NoteIDE）v1.4.5

Windows 10/11 x64 原生文本编辑器 + 轻量 IDE。C++20 / Win32 / Direct2D，全部功能离线可用。

本文件只说明三件事：**① v1.4.5 的功能；② 两个可执行程序版本的区别；③ 具体操作方式**。
逐版本整改记录、验收矩阵与安全审计等工程文档见 [`docs/`](docs/) 目录。

- 当前版本：`v1.4.5`（VERSIONINFO `1.4.5.0`）
- 支持系统：Windows 10 1903+（Build 18362+）/ Windows 11，x64
- 运行依赖：无。静态 CRT，不需要安装 VC++ 运行库，不需要 .NET / WebView2 / 网络
- 发布产物：独立版（standalone）+ 便携版（portable）两个绿色包，不含安装程序

---

# 一、v1.4.5 功能

## 1.1 产品概述

一个进程一个窗口，多标签编辑；打开单个文件时是极简记事本，打开文件夹时自动进入 IDE 状态
（文件树、构建、输出/问题面板、符号与引用导航）。所有能力（语法高亮、LSP、构建、外部 Agent 接口）
均为本地进程内能力，不访问网络。

## 1.2 启动、单实例与文件

- **单实例**：重复启动会转发到已运行窗口并打开新文件/目录；`-n` 可强制新开独立窗口。
- **冷启动**：实测首帧中位约 94.6 ms（8 次采样，全部 < 150 ms）。
- **打开方式**：命令行路径、文件对话框、拖放（文件或文件夹拖入窗口）、最近文件列表。
- **定位打开**：支持 `文件.cpp:42:10` 形式直接跳转到指定行列。
- **多标签**：新建/打开/保存/另存为/关闭/全部保存；标签溢出时提供下拉列表切换。
- **工作区**：打开目录即建立工作区（文件树 + 工作区搜索 + 工程索引）；可关闭文件夹回到单文件态。
- **会话与草稿**：退出后恢复上次打开的标签与光标位置；未保存内容写入草稿目录，下次启动可恢复。
- **编码与换行符**：自动探测 UTF-8、UTF-8 BOM、UTF-16 LE/BE、系统 ANSI；保存时保持原编码与 LF/CRLF，
  可手动切换编码/换行符（无损往返）。
- **外部修改检测**：文件被其它程序改动/删除时给出提示，可选择重新加载或保留本地内容。
- **大文件**：100 MB 文件可秒开（PieceTable + 行索引）；超大文件进入只读保护模式。
- **安全保存**：原子写盘（临时文件 + 替换），写失败不破坏原文件；可配置保存时清理行尾空格。

## 1.3 编辑能力

- PieceTable 编辑内核，撤销/重做按事务分组（一次批量编辑 = 一次 `Ctrl+Z`）。
- 行操作：复制当前行、删除当前行、上移/下移行、增加/减少缩进、切换注释、清理行尾空格。
- 输入辅助：自动闭合括号/引号、智能缩进、匹配括号高亮、当前行高亮。
- 显示辅助：行号、空白字符、缩进参考线、自动换行、编程连字、彩虹括号、平滑滚动。
- 缩放：`Ctrl++` / `Ctrl+-` / `Ctrl+0`（全局 UI 缩放独立于编辑器字号）。

## 1.4 查找、替换与跳转

- 查找/替换（`Ctrl+F` / `Ctrl+H`）：大小写敏感、全词、正则（PCRE2）、结果显示；`F3` / `Shift+F3` 循环。
- 百万行级查找：BMH 扫描（实测 < 150 ms），正则走 PCRE2。
- 跳转：转到行（`Ctrl+G`）、快速打开文件（`Ctrl+P`）、工作区符号（`Ctrl+T`）、文件大纲
  （`Ctrl+Shift+O`）、转到定义（`F12`）、查找所有引用（`Shift+F12`）、预览定义（`Alt+F12`）、
  导航历史（`Alt+←` / `Alt+→`）。
- 快速修复（`Ctrl+.`）：缺分号、缺 `end`、JSON 语法等可一键修复，且可单步撤销。
- 转跳弹层支持键盘选择、鼠标点击、滚轮翻页。

## 1.5 语法高亮、折叠与诊断

- **17 门 Tree-sitter 语法（增量解析）**：C、C++、Lua、JSON、CMake、Markdown、PowerShell、Batch、
  Python、Go、C#、Bash、Rust、JavaScript、TypeScript、YAML、TOML。
- **22 套声明式语法规则**：Shell、SQL、HTML、XML、CSS、Java、INI、Makefile、Dockerfile、JSONC、
  C#、Go、Python、JavaScript、TypeScript、Lua、PowerShell、Batch、CMake、TOML、YAML、JSON。
- **代码折叠**：可点击行号槽折叠；折叠后显示 `⋯ N 行` 摘要，光标可绕行。
- **面包屑**：路径 + AST 符号作用域两段显示，点击可弹出同级符号快速跳转。
- **语法诊断**：Tree-sitter `ERROR`/`MISSING` 实时标错；问题面板可点击跳转。
- **引用感知**：行内 `N refs` 提示，`Shift+F12` 跨工程列出引用。

## 1.6 语言服务（LSP）

- 自动发现主机已安装的语言服务器：clangd、pyright/pylsp、gopls、csharp-ls、tsserver、
  bash-language-server；不捆绑任何 LSP 二进制。
- 能力（按服务支持情况生效）：语义补全（与本地补全合并）、诊断、语义高亮、格式化、跳转定义/引用。
- 允许通过 `lsp/servers.json` 追加/覆盖服务器命令与参数；所有可执行文件仍经过信任策略校验。
- 服务缺失或启动失败时自动降级为纯本地能力（语法高亮/本地补全/本地诊断），不弹阻塞框。

## 1.7 工程、工具链与构建

- **工程根自动识别**：根据 `.git`、`CMakeLists.txt`、`compile_commands.json`、`Cargo.toml`、`go.mod`、
  `package.json`、`.clangd`、`.luarc.json` 等标记向上嗅探工作区根，并据此启用索引/LSP/文件树。
- **工具链自动嗅探**：通过 vswhere、注册表、PATH 探测 MSVC 编译器、Windows SDK、CMake、Ninja；
  结果缓存以加速后续启动；工具链管理器可查看/刷新/手动指定路径。
- **构建预设**：内置 Debug / Release 预设，可新增自定义预设（名称、参数、目标）；构建参数可视化编辑。
- **构建与运行**：`F7` 构建、`F5` 构建并运行、`Ctrl+Shift+F5` 停止（结束整个进程树）、`运行上次构建`。
- **输出/问题面板**：编译输出逐行显示，构建诊断可点击定位到源行；问题面板汇总当前文件的语法/语义诊断。
- **工作区信任**：首次打开工作区需要显式信任（`工具 → 信任当前工作区`）；未受信工作区不执行工具链、
  不允许外部 Agent 写入。

## 1.8 AI / ACP 与外部 Agent 活体接口

- **内置 Agent 面板（ACP 客户端，`Ctrl+Shift+A`）**：配置任意 ACP 兼容 Agent 程序（自动探测或手动路径、
  参数、受控环境变量），在面板内发起会话、查看流式消息、处理权限请求、终止/断开连接。
- **外部 Agent 活体接口（EXT-AGENT-01，需显式开启）**：外部程序通过 Windows 命名管道 + JSON-RPC(NDJSON)
  直接操作**正在运行**的 IDE：
  - 读取未保存的缓冲区内容与 revision；多行编辑并按一次 `Ctrl+Z` 整体撤销；
  - 打开/保存/关闭文件，可在受信工作区内新建文件与多级子目录；
  - 查询前台/最小化状态、打开标签列表、活动标签、工作区根；
  - 工作区信任、权限模式、owner-only 管道 DACL、会话令牌恒定时间校验、路径规范化与
    符号链接/联接点逃逸封堵、帧/文件大小上限等门禁全部生效。
- **无头 ACP 模式**：`--acp-server` 以 stdio 提供 ACP 工作区能力（供外部编排器调用）；
  `--acp-attach` 作为桥接进程把 stdin/stdout 转发到运行中的 GUI 实例。

## 1.9 界面、主题与个性化

- 主题模式：跟随系统 / 深色 / 浅色；内置 5 套主题：Soft Slate Dark、IDE Dark、Notepad Light、
  Warm Paper Light、High Contrast（高对比无障碍）；代码配色随主题切换。
- 字体与字号、编程连字、DPI 自适应（PerMonitorV2，100%–200% 已验证）、暗色标题栏 + Windows 11 圆角。
- 全部快捷键可在“帮助 → 键盘快捷方式”中查看与重新绑定，保存在配置文件中。
- 中文输入法（IME）全链路支持（编辑器、Agent 面板输入框、弹层），候选窗定位正确。
- 设置界面 5 页：外观与主题、编辑器排版、智能感知与会话、工具链与构建、AI / ACP。
- 状态栏：光标行列、选区大小、编码、换行符、语言、主题；点击编码/换行符/语言等区域可直接切换。

## 1.10 v1.4.5 相对 v1.4.4 的功能变化

**功能移除**

- 移除「实验性半透明（Mica / DirectComposition）」主题选项与 `appearance.experimentalMica` 配置；
  外观设置页不再提供该开关，旧配置文件中的该键被静默忽略（不报错、不回写）。
- 移除 `NPIDE_RENDERER` 渲染后端环境变量（不再能切换到合成渲染路径）。

**行为修正与增强**

- 关闭最后一个标签页不再抢占窗口焦点（后台/最小化状态下操作不被中断）。
- 单文件启动识别到工程根后，会按项目根自动启用外部 Agent 活体接口（受开关与信任约束）。
- 外部 Agent 读取：`> 16 MiB` 与 `4–16 MiB` 两档均在读盘/拷贝前直接返回 `-32002`，不再先读入再拒绝。
- 编辑冲突（`expectedRevision` 不匹配）时，本次请求自动打开的未修改标签会被静默回滚关闭。
- 状态栏“（可 Ctrl+Z 单步撤销）”提示不再被随后的状态刷新覆盖。
- 符号链接/联接点安全：工作区内指向工作区外的链接下新建文件/子目录一律返回 `-32001`，磁盘零创建。
- 并发安全：UI 回调不再可能在后台线程执行（队列饱和时也只排队，不内联执行）。
- 体积与启动：两个 EXE 相对 v1.4.4 各缩小约 64 KB；冷启动中位由 114.4 ms 降至 94.6 ms。

## 1.11 本版本不提供的能力

- 多光标编辑、Minimap、界面多语言（i18n 词表）尚未实现。
- 无插件系统/扩展市场；无联机协作、无遥测、无自动更新。
- 不提供安装程序（仅绿色包）；发布包未做 Authenticode 数字签名。

---

# 二、两个可执行程序版本说明

两个包由**不同编译开关**构建，二进制与哈希不同，功能完全一致，差异在「资源是否内嵌」与
「配置数据存放位置」。

## 2.1 共同点

| 项 | 说明 |
|---|---|
| 运行库 | 静态 CRT（`/MT`），无需安装 VC++ Redistributable |
| 依赖 DLL | 仅 Windows 系统 DLL（15 个），无任何第三方运行时、无网络 DLL |
| 安全加固 | ASLR / DEP / CFG / High-Entropy VA / `/GS` / Guard CF 全开 |
| 支持系统 | Windows 10 1903+ / Windows 11 x64 |
| 分发形式 | ZIP 绿色包，解压即用；无安装器、无注册表写入 |
| 签名 | 未签名（首次运行可能出现 SmartScreen 提示，可选择“仍要运行”） |

## 2.2 对照表

| 项 | 独立版 `NotePad-LiteIDE-1.4.5-standalone` | 便携版 `NotePad-LiteIDE-1.4.5-portable` |
|---|---|---|
| 构建开关 | `NPIDE_STANDALONE_EMBED_ONLY=ON` | 关闭（默认） |
| 目录内容 | `NotePadLiteIDE.exe`、`README.md`、`SBOM.md` | `NotePadLiteIDE.exe`、`portable.flag`、`themes/`（5 套主题）、`syntaxes/`（22 套规则）、`lsp/servers.json`、`README.md`、`SBOM.md` |
| 主题/语法资源 | 全部内嵌在 EXE 中；忽略外置 `themes/`、`syntaxes/` 目录 | 内置 + **读取并允许覆盖**外置 `themes/*.json`、`syntaxes/*.json`（可自行增改主题与语法规则） |
| LSP 清单 | 内嵌；若同目录存在 `lsp/servers.json` 也会被读取 | 附 `lsp/servers.json`，可直接编辑增删服务器 |
| 配置文件 | `%APPDATA%\NotePad-LiteIDE\config.json`、`trust.json` | `<EXE 所在目录>\userdata\config.json`、`trust.json` |
| 会话/草稿/缓存 | `%LOCALAPPDATA%\NotePad-LiteIDE\`（session、drafts、cache） | `<EXE 所在目录>\userdata\`（session、drafts、cache） |
| 数据随程序迁移 | 否（随 Windows 用户账户） | **是**：整个目录复制到新机器即可带走配置/信任/会话 |
| EXE 体积 | 6,507,008 B（6,354.5 KB） | 6,522,368 B（6,369.5 KB） |
| EXE SHA-256（前 16 位） | `423ec7f532c5869c` | `d93b2e43f7d8b9cf` |
| 典型用途 | 单文件分发、固定机器、每用户安装 | U 盘/绿色软件、隔离测试、需要自定义主题/语法/LSP 清单 |

> 说明：`--portable` 命令行参数可让**任意**产物（包括独立版）强制使用 EXE 同级 `userdata/` 数据目录；
> 当该目录不可写时自动降级到 `%TEMP%\NotePad-LiteIDE-<pid>\`，不会污染用户配置。

## 2.3 独立版（standalone）

- 只有一个 EXE 承载全部内置资源，最适合“下载单文件就能用”的场景。
- 不读取外置 `themes/` 与 `syntaxes/`（避免被同目录的其它资源影响），外观与语法固定为内置版本。
- 配置写入当前 Windows 用户的 Roaming AppData，会话/草稿写入 Local AppData；卸载=删除目录+删除这两个
  用户目录。

## 2.4 便携版（portable）

- 目录内自带 `portable.flag`，程序据此把**所有**用户数据写入同级 `userdata/`，适合放 U 盘或测试环境。
- 外置资源可自定义（修改后重启程序生效）：
  - `themes/*.json`：主题定义文件；新增文件即新增主题（同名覆盖内置主题）。
  - `syntaxes/*.json`：声明式语法规则；可按现有文件格式新增语言或调整规则。
  - `lsp/servers.json`：语言服务器清单，格式为 `{"servers":[{"language":"python","command":"<路径或命令>","args":["--stdio"]}]}`；
    相对路径按该 JSON 所在目录解析，命令仍受信任策略校验。
- 便携版目录可整体打包/拷贝；清除个人数据只需删除 `userdata/`。

## 2.5 如何选择

| 你的情况 | 建议 |
|---|---|
| 只想用一个 exe，不关心资源定制 | 独立版 |
| 放 U 盘、多台机器保持一致配置 | 便携版 |
| 需要改主题/语法规则、加自己的 LSP 服务器清单 | 便携版 |
| 多人共用一台电脑、按用户隔离配置 | 独立版 |

---

# 三、操作功能

## 3.1 启动与命令行参数

```text
NotePadLiteIDE.exe [选项] [文件或目录 ...]
```

| 参数 | 说明 |
|---|---|
| `文件路径` | 打开单个文件（极简记事本态） |
| `目录路径` | 作为工作区打开（文件树 + 输出面板 + 工程索引） |
| `file.cpp:42:10` | 打开文件并定位到第 42 行第 10 列 |
| `多个文件` | 分别作为标签页打开 |
| `-n`, `--new-window` | 强制新开独立窗口（绕过单实例转发） |
| `--safe-mode` | 安全模式：不自动探测工具链、不启动 LSP |
| `--profile <名称>` | 指定工具链预设名称 |
| `--portable` | 强制使用 EXE 同级 `userdata/` 数据目录 |
| `--open-settings` | 启动后自动打开 `userdata/config.json`（调试/截图） |
| `--open-shortcuts` | 启动后打开交互式键盘快捷方式映射（调试/截图） |
| `--smoke [毫秒]` | 冒烟自检：渲染若干帧后自动退出（默认 1500 ms） |
| `--benchmark` | 无交互基准：打印首帧耗时与工作集后退出 |
| `--acp-server` | 无头 ACP 模式：stdin/stdout 上提供 NDJSON 工作区能力 |
| `--acp-workspace <目录>` | 配合 `--acp-server` 指定受信工作区根 |
| `--acp-print-caps` | 输出 ACP 能力清单（单行 NDJSON）后退出 |
| `--acp-attach` | 无头桥接进程：把 stdin/stdout 转发到运行中的 GUI 实例 |
| `--pid <进程号>` | 配合 `--acp-attach` 指定目标 IDE 进程 |
| `--open-agent-panel` / `--open-lsp-panel` / `--open-toolchain-presets` / `--open-quickjump` | 启动后直接打开对应面板/弹层（调试/截图） |
| `-h`, `--help` / `--print-help` | 帮助（弹窗 / stdout） |
| `-v`, `--version` / `--print-version` | 版本（弹窗 / stdout） |
| `--self-test-config-lifecycle` | 配置生命周期自检（单行 JSON） |

示例：

```bat
NotePadLiteIDE.exe "D:\work\demo.cs"
NotePadLiteIDE.exe "D:\work\project"            :: 作为工作区打开
NotePadLiteIDE.exe "D:\work\demo.cs:120:5"      :: 打开并定位
NotePadLiteIDE.exe -n "D:\work\a.txt"           :: 强制新窗口
```

## 3.2 菜单结构

| 菜单 | 主要命令 |
|---|---|
| 文件 | 新建、新窗口、打开文件/文件夹、关闭文件夹、保存、另存为、全部保存、关闭标签页/窗口、最近文件、退出 |
| 编辑 | 撤销/重做、剪切/复制/粘贴/全选、复制行、删除行、上移/下移行、切换注释、增减缩进、清理行尾空格 |
| 搜索 | 查找、替换、查找下一个/上一个、转到行、快速打开文件、在文件夹中查找 |
| 视图 | 文件树、输出面板、Agent 面板、面包屑、专注模式、自动换行、空白字符、缩进参考线、缩放、切换主题/主题模式 |
| 导航 | 转到定义、查找所有引用、文件大纲、工作区符号、快速修复、下一个/上一个标签页 |
| 构建 | 构建、构建并运行、运行上次构建、停止、Debug/Release 预设 |
| 工具 | 工具链管理器、刷新工具链、信任当前工作区、设置 |
| 帮助 | 键盘快捷方式、关于 |

## 3.3 默认快捷键

| 操作 | 快捷键 | 操作 | 快捷键 |
|---|---|---|---|
| 新建文件 | `Ctrl+N` | 新窗口 | `Ctrl+Shift+N` |
| 打开文件 | `Ctrl+O` | 保存 | `Ctrl+S` |
| 另存为 | `Ctrl+Shift+S` | 关闭标签页 | `Ctrl+W` |
| 关闭窗口 | `Ctrl+Shift+W` | 撤销 | `Ctrl+Z` |
| 重做 | `Ctrl+Y` / `Ctrl+Shift+Z` | 剪切/复制/粘贴 | `Ctrl+X` / `Ctrl+C` / `Ctrl+V` |
| 全选 | `Ctrl+A` | 复制当前行 | `Ctrl+D` |
| 切换注释 | `Ctrl+K` | 上移/下移行 | `Alt+↑` / `Alt+↓` |
| 查找 | `Ctrl+F` | 替换 | `Ctrl+H` |
| 查找下一个/上一个 | `F3` / `Shift+F3` | 转到行 | `Ctrl+G` |
| 快速打开文件 | `Ctrl+P` | 在文件夹中查找 | `Ctrl+Shift+F` |
| 下一个/上一个标签 | `Ctrl+Tab` / `Ctrl+Shift+Tab` | 转到定义 | `F12` |
| 查找所有引用 | `Shift+F12` | 预览定义 | `Alt+F12` |
| 后退/前进 | `Alt+←` / `Alt+→` | 文件大纲 | `Ctrl+Shift+O` |
| 工作区符号 | `Ctrl+T` | 快速修复 | `Ctrl+.` |
| 自动换行 | `Alt+Z` | 面包屑开关 | `Ctrl+Shift+B` |
| 文件树开关 | `Ctrl+B` | 输出面板开关 | `Ctrl+J` |
| 专注模式 | `F11` | 放大/缩小/重置 | `Ctrl++` / `Ctrl+-` / `Ctrl+0` |
| Agent 面板 | `Ctrl+Shift+A` | 构建 | `F7` |
| 构建并运行 | `F5` | 停止构建 | `Ctrl+Shift+F5` |

> 其余命令（保存全部、删除行、增减缩进、清理行尾空格、显示空白字符、切换主题、工具链管理器、
> 信任工作区、设置、快捷键映射等）通过对应菜单使用；所有快捷键均可在“帮助 → 键盘快捷方式”中修改。

## 3.4 设置（工具 → 设置，5 页）

| 页面 | 可调项 |
|---|---|
| 外观与主题 | 主题模式（跟随系统/深色/浅色）、内置主题（5 套）、字体、字号、编程连字、渲染与表面选项 |
| 编辑器排版 | 自动换行、Tab 宽度、插入空格、显示行号、显示空白字符、缩进参考线、彩虹括号、当前行高亮、自动闭合括号、智能缩进、保存时清理行尾空格、滚动灵敏度 |
| 智能感知与会话 | 面包屑、文件树、工程自动识别、LSP 开关、工作区索引、会话恢复、退出时确认未保存、默认编码/换行符、最近文件数量 |
| 工具链与构建 | 活动工具链、刷新嗅探、Debug/Release 快捷切换、构建预设管理（新增/编辑/删除/参数） |
| AI / ACP | Agent 程序（自动发现/手动路径/参数/环境变量）、权限模式、写操作确认、允许终端、外部 Agent 前后台活体接口开关、打开 `config.json` |

设置保存后即时生效（外置资源类改动需重启程序）；也可直接编辑 `config.json`（设置页提供“打开 config.json”按钮），程序原子保存配置。

## 3.5 外部 Agent 活体接口操作步骤

**开启（在 GUI 内）**

1. `工具 → 设置 → AI / ACP`，打开「外部 Agent 前后台活体接口」；
2. 确认工作区已受信任（`工具 → 信任当前工作区`），未受信工作区不会启动接口；
3. 需要写入时，将权限模式设为允许写（`readOnly` 模式下所有写操作返回 `-32000`；默认 `ask + confirmWrite`
   对非交互通道按只读处理，需显式预授权）；
4. 开启后程序在数据目录生成发现清单：
   - `<userdata>/run/live-agent.json`（最近实例）
   - `<userdata>/run/live-agent-<pid>.json`（按进程区分，多开时使用）

清单字段：`protocolVersion`、`pid`、`pipeName`（形如 `\\.\pipe\NotePadLiteIDE-Agent-v1-<pid>`）、
`token`、`workspaceRoot`、`capabilities`、`startedAt`。清单与管道均为 owner-only ACL。

**协议**

- 传输：Windows 命名管道；报文：NDJSON（每行一个 JSON-RPC 2.0 请求/响应）。
- 首个请求必须是令牌握手：`initialize`，参数 `{"token":"<清单中的 token>"}`；未握手前其它方法一律拒绝。
- 读写均针对**受信工作区**内的路径，路径会被规范化并解析符号链接/联接点，越界返回 `-32001`。

**方法一览**

| 方法 | 参数 | 返回 / 行为 |
|---|---|---|
| `initialize` | `token` | 建立会话（必需，先于其它所有方法） |
| `ide/status` | 无 | `pid`、`foreground`、`minimized`、`workspaceRoot`、`openTabs[{uri,path,revision,dirty,languageId}]`、`activeTab` |
| `editor/open` | `path`、`focusTab`(可选)、`activateWindow`(可选) | 打开文件（未打开则自动打开；受信工作区内不存在则绑定新空文档） |
| `editor/read` | `path`、`line`/`limit`(可选，按行窗口) | `content`、`revision`、`path`；> 4 MiB 或 > 16 MiB 直接 `-32002` |
| `editor/applyEdits` | `path`、`expectedRevision`（或 `force:true`）、`edits[{startLine,startColumn,endLine,endColumn,newText}]` | 批量多行编辑（UTF-16 列坐标）；整批一次撤销；成功返回新 `revision` 与 `dirty`；冲突返回 `-32010` 并回滚本次自动打开的标签 |
| `editor/save` | `path`、`force`(可选) | 原子保存到磁盘（可自动创建受信工作区内缺失父目录） |
| `editor/close` | `path`、`force`(可选) | 关闭标签；脏缓冲区未 `force` 时返回 `-32000` |
| `fs/read_text_file` | `path`、`line`/`limit`(可选) | 文本内容（同 `editor/read` 上限） |
| `fs/write_text_file` | `path`、`content` | 整文覆盖写入（先自动打开/新建成新文档再保存；单次内容上限 8 MiB） |

**错误码**

| 码 | 含义 |
|---|---|
| `-32000` | 权限拒绝：工作区未受信、只读模式、脏缓冲区关闭被拒 |
| `-32001` | 路径越界：超出受信工作区、符号链接/联接点逃逸、路径无法解析 |
| `-32002` | 超限：读结果 > 4 MiB 帧上限、读文件 > 16 MiB、写内容超限 |
| `-32010` | 版本冲突：`expectedRevision` 与当前 revision 不一致 |
| `-32602` | 参数错误（如缺少 `path`/`edits`/`expectedRevision`） |
| `-32603` | 内部错误 |

**注意**

- 所有操作都在**运行中的编辑器缓冲区**上完成：Agent 可以看到未保存内容，编辑后用户可 `Ctrl+Z` 单步撤销。
- 状态栏会显示“外部 Agent 已编辑 <文件>（可 Ctrl+Z 单步撤销）”提示，不会被后续刷新覆盖。
- 关闭 IDE 会删除本次实例的发现清单；异常退出留下的清单会被下一次启动自动清理。

## 3.6 内置 Agent 面板（ACP 客户端）与无头 ACP

**内置面板**：`Ctrl+Shift+A`（或 `视图 → Agent 面板`）打开。

1. 在 `设置 → AI / ACP` 配置 Agent 程序：可自动探测或手动填写程序路径、启动参数、受控环境变量；
   可保存多个配置（Profile）；
2. 面板内选择 Profile → 连接 → 输入任务 → 发送；流式消息逐条显示；
3. 涉及写文件/执行命令的请求会显示权限确认卡（依权限模式而定），可逐条允许/拒绝；
4. 面板内可随时终止当前会话或断开重连；隐藏面板不结束会话（会话由“断开”或切换 Profile 结束）。

**无头模式（供外部编排器/脚本使用）**

```bat
:: 作为 ACP 服务进程（stdio NDJSON），指定受信工作区
NotePadLiteIDE.exe --acp-server --acp-workspace "D:\work\project"

:: 桥接进程：把 stdin/stdout 转发给正在运行的 GUI 实例
NotePadLiteIDE.exe --acp-attach --pid 12345
```

## 3.7 工作区信任操作

- 首次打开目录会显示未受信提示条；点击提示条或 `工具 → 信任当前工作区` 完成信任。
- 工作区列表与信任状态保存在 `trust.json`；不受信时：工具链构建、LSP、工作区索引、外部 Agent 写入均不启用。
- 切换/关闭文件夹会停止当前工作区对应的活体接口实例。

## 3.8 外置资源操作（便携版）

| 想做什么 | 操作 |
|---|---|
| 新增/修改主题 | 编辑 `themes/<名称>.json`（参照内置主题字段），重启后生效；同名文件覆盖内置主题 |
| 新增/调整语法规则 | 编辑 `syntaxes/<语言>.syntax.json`（参照 schemaVersion 1 的现有文件），重启后生效 |
| 增加 LSP 服务器 | 编辑 `lsp/servers.json`，如 `{"servers":[{"language":"python","command":"C:/tools/pyright-langserver.cmd","args":["--stdio"]}]}`，重启后在“智能感知”中可见 |
| 恢复内置默认 | 删除对应外置文件即可回落到内置资源 |

## 3.9 会话、草稿与数据清理

- 正常退出会保存会话（打开的标签/光标/滚动位置），下次启动自动恢复；可在设置中关闭“会话恢复”。
- 未保存内容自动写入草稿目录，异常退出后可恢复。
- 清理个人数据：
  - 独立版：删除 `%APPDATA%\NotePad-LiteIDE` 与 `%LOCALAPPDATA%\NotePad-LiteIDE`；
  - 便携版：删除 EXE 同级 `userdata/`。
- `trust.json` 删除后需重新信任工作区；`config.json` 删除后恢复默认设置。

## 3.10 常见提示与处理

| 现象 | 原因与处理 |
|---|---|
| 启动时提示“路径被拒绝” | 路径含非法字符/保留设备名，改用有效路径（必要时整体加引号） |
| 文件打开为只读 | 文件超大进入只读保护，或文件属性只读；关闭后修改属性再打开 |
| 构建不可用/无工具链 | 未安装 VS 生成工具，或工作区未受信；安装后 `工具 → 刷新工具链` |
| 外部 Agent 返回 `-32000` | 工作区未受信、权限模式为 `readOnly`，或 `confirmWrite` 未预授权 |
| 外部 Agent 返回 `-32001` | 请求路径越出受信工作区，或经过指向外部的符号链接/联接点 |
| 外部 Agent 返回 `-32002` | 读取内容超过 4 MiB 帧或 16 MiB 读上限；请改读行窗口或直接读磁盘文件 |
| 外部 Agent 返回 `-32010` | 目标缓冲区已被修改：重新 `editor/read` 获取最新 `revision` 后重试，或显式 `force` |
| SmartScreen 提示 | 发布包未签名；确认来源后选择“仍要运行” |

---

## 附：工程文档索引

| 文档 | 内容 |
|---|---|
| [`docs/ACCEPTANCE.md`](docs/ACCEPTANCE.md) | 验收矩阵与逐项实测记录（含已知偏差） |
| [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) | 分层架构、线程模型、安全边界、ACP/活体接口设计 |
| [`docs/BENCHMARK.md`](docs/BENCHMARK.md) | 冷启动/内存/编辑内核基准数据 |
| [`docs/PERF-SIZE-AUDIT.md`](docs/PERF-SIZE-AUDIT.md) | v1.4.5 修订前置体积/性能预审与实测 |
| [`docs/SEC-CODE-AUDIT.md`](docs/SEC-CODE-AUDIT.md) | 安全红线静态审计 |
| [`docs/SBOM.md`](docs/SBOM.md) | 第三方依赖版本/哈希/许可证 |
| [`docs/README-FULL.md`](docs/README-FULL.md) | 完整工程纪实（逐版本整改要点与门禁口径） |
| [`docs/evidence/`](docs/evidence/) | 各轮验收的真实日志证据 |
