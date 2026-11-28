# NotePad-LiteIDE（v1.4.5）详细功能使用说明书

> 本文档整理自 [NotePad-LiteIDE](NotePad-LiteIDE/README.md) 工程文档，涵盖软件版本选择、命令行启动、核心编辑、语法与 LSP、工程构建、AI / ACP 面板以及外部 Agent 活体接口的完整使用说明。

---

## 一、版本选择与安装运行

本程序为 Windows 10 1903+ / Windows 11 x64 原生绿色软件（C++20 / Win32 / Direct2D），静态 CRT 编译，无任何第三方运行库或网络依赖，解压即用。

| 版本 | 特点与适用场景 | 配置与数据存放位置 |
| :--- | :--- | :--- |
| **独立版（standalone）** | 单文件集成所有内置主题/语法资源，适合单机固定使用、多人共用电脑按用户隔离配置。 | `%APPDATA%\NotePad-LiteIDE\`（配置/信任）<br>`%LOCALAPPDATA%\NotePad-LiteIDE\`（会话/草稿/缓存） |
| **便携版（portable）** | 含 `portable.flag`，支持外置自定义 `themes/`、`syntaxes/`、`lsp/servers.json`，适合放 U 盘或跨机迁移。 | 程序同级目录 `userdata\`（删除该目录即可清空个人数据） |

> **提示**：
> - 任意版本加上 `--portable` 启动参数均可强制使用同级 `userdata\` 目录。
> - 发布包未做数字签名，首次运行若遇 Windows SmartScreen 提示，选择“仍要运行”即可。

---

## 二、启动方式与命令行参数

支持直接双击启动、拖放文件/文件夹入窗口，或通过命令行调用：

```bat
NotePadLiteIDE.exe [选项] [文件或目录 ...]
```

### 常用启动参数

| 参数 | 说明 |
| :--- | :--- |
| `文件路径` | 以极简记事本模式打开单个文件 |
| `file.cpp:42:10` | 打开文件并直接定位到第 42 行第 10 列 |
| `目录路径` | 作为工作区打开（激活文件树、输出面板、工程索引，进入轻量 IDE 模式） |
| `-n`, `--new-window` | 强制新开独立窗口（默认单实例，重复启动会转发到已有窗口） |
| `--safe-mode` | 安全模式：不自动探测工具链、不启动 LSP |
| `--portable` | 强制使用 EXE 同级 `userdata/` 数据目录 |
| `--profile <名称>` | 指定工具链预设名称 |
| `--acp-server --acp-workspace <目录>` | 无头 ACP 服务模式：在 stdin/stdout 上提供 NDJSON 工作区能力 |
| `--acp-attach --pid <进程号>` | 无头桥接进程：将 stdin/stdout 转发到运行中的 GUI 实例 |
| `--smoke [毫秒]` / `--benchmark` | 冒烟自检 / 首帧耗时与工作集基准测试 |

---

## 三、核心编辑与文件管理

### 1. 文件与工作区
* **多标签与会话恢复**：支持多标签编辑、标签溢出下拉切换；正常退出自动保存标签与光标位置，未保存内容自动写入草稿目录防丢失。
* **大文件与安全写盘**：采用 PieceTable 内核，100 MB 大文件可秒开（超大文件自动进入只读保护）；保存采用原子写盘（临时文件 + 替换），支持外部修改检测提示。
* **编码与换行符**：自动探测 UTF-8、UTF-8 BOM、UTF-16 LE/BE、系统 ANSI；保持原编码与 LF/CRLF 无损往返，点击**底部状态栏**对应区域可直接切换。

### 2. 编辑与查找跳转
* **事务级撤销**：批量编辑或外部 Agent 修改支持一次 `Ctrl+Z` 整体撤销。
* **输入与排版辅助**：自动闭合括号/引号、智能缩进、匹配括号高亮、彩虹括号、缩进参考线、编程连字、显示空白字符、中文输入法（IME）全链路支持。
* **百万行级搜索**：`Ctrl+F`（查找）/ `Ctrl+H`（替换），支持大小写、全词、PCRE2 正则；`Ctrl+Shift+F` 在整个文件夹中查找。
* **快速导航**：
  * `Ctrl+P`：快速打开工作区文件
  * `Ctrl+G`：转到指定行
  * `Ctrl+Shift+O`：当前文件大纲
  * `Ctrl+T`：工作区符号搜索
  * `F12` / `Alt+F12` / `Shift+F12`：转到定义 / 预览定义 / 查找所有引用
  * `Alt+←` / `Alt+→`：导航历史后退/前进
  * `Ctrl+.`：快速修复（如缺分号、JSON 语法等一键修复）

---

## 四、语法高亮、LSP 与代码折叠

* **本地语法引擎**：内置 **17 门 Tree-sitter 增量解析**（C、C++、Python、Go、Rust、JS/TS、C#、Lua、JSON、CMake、Markdown、PowerShell、Batch、Bash、YAML、TOML）及 **22 套声明式语法规则**。
* **代码折叠与面包屑**：点击行号槽可折叠代码块；顶部面包屑显示路径与 AST 作用域，点击可快速跳转同级符号。
* **LSP 语言服务**：自动探测本机已安装的 `clangd`、`pyright`/`pylsp`、`gopls`、`csharp-ls`、`tsserver`、`bash-language-server`（不捆绑二进制），提供语义补全、诊断、格式化与跳转；若未安装则自动静默降级为纯本地能力。

---

## 五、工程构建与工作区信任

### 1. 工作区信任（安全门禁）
* 首次打开目录会弹出未受信提示条，需点击提示条或通过 **`工具 → 信任当前工作区`** 授权（记录在 `trust.json`）。
* **未受信工作区**下，工具链构建、LSP、工作区索引与外部 Agent 写入均被禁用。

### 2. 工具链与构建
* **自动嗅探**：自动探测本机 MSVC、Windows SDK、CMake、Ninja，可在 **`工具 → 工具链管理器`** 中查看、刷新或手动指定路径。
* **构建预设与运行**：支持 Debug / Release 及自定义构建预设。
  * `F7`：构建
  * `F5`：构建并运行
  * `Ctrl+Shift+F5`：停止运行（结束整个进程树）
* **问题与输出面板**（`Ctrl+J` 开关）：编译输出逐行显示，点击构建诊断或语法报错可直接跳转到对应源码行。

---

## 六、AI 能力：内置 Agent 面板（ACP 客户端）

* **打开方式**：按 `Ctrl+Shift+A`（或 `视图 → Agent 面板`）。
* **配置与使用**：
  1. 在 **`工具 → 设置 → AI / ACP`** 中配置兼容 ACP 的 Agent 程序（支持多 Profile、自动探测或手动指定路径/参数/环境变量）。
  2. 在面板内选择 Profile → 连接 → 输入任务即可查看流式回复。
  3. 涉及写文件或执行终端命令时，会按权限模式弹出确认卡供逐条允许或拒绝。
  4. 隐藏面板不会结束会话，需通过“断开”或切换 Profile 结束。

---

## 七、外部 Agent 活体接口（EXT-AGENT-01）使用指南

外部 Agent 活体接口允许外部 AI 编排器或脚本通过 **Windows 命名管道 + JSON-RPC (NDJSON)**，或通过 **`--acp-attach` 无头桥接（Stdio）** 直接读写**正在运行**的 IDE 缓冲区。

### 1. 前置条件与配置（两种方式通用）

1. **启用活体接口与写权限**：可通过 GUI（`工具 → 设置 → AI / ACP`）开启，或直接编辑 `config.json`（便携版位于 `<EXE目录>\userdata\config.json`，独立版位于 `%APPDATA%\NotePad-LiteIDE\config.json`）：
   ```json
   {
     "acp": {
       "externalAgentApi": true,
       "autoDiscover": true,
       "confirmWrite": false,
       "allowTerminal": true,
       "permissionMode": "auto"
     }
   }
   ```
   > **注意**：若 `permissionMode` 为 `"readOnly"`，或处于未预授权的 `"ask"` + `"confirmWrite": true` 状态，所有写操作都会返回 `-32000`。
2. **信任目标工作区**：
   * **GUI 操作**：打开项目目录后，点击顶部提示条或菜单 **`工具 → 信任当前工作区`**。
   * **自动化预配置**：编辑 `userdata/trust.json`（路径使用小写 + 正斜杠）：
     ```json
     {
       "version": 1,
       "trustedRoots": ["d:/work/my_project"]
     }
     ```
3. **获取连接清单（`live-agent.json`）**：启动 IDE 并打开受信工作区后，程序会在 `run/` 目录生成连接清单（owner-only ACL 保护）：
   * **默认清单（最近实例）**：`<userdata>/run/live-agent.json`（便携版在 EXE 同级 `userdata\`；独立版在 `%LOCALAPPDATA%\NotePad-LiteIDE\`）
   * **多开按进程区分**：`<userdata>/run/live-agent-<pid>.json`

   清单示例：
   ```json
   {
     "protocolVersion": "1.0",
     "pid": 12345,
     "pipeName": "\\\\.\\pipe\\NotePadLiteIDE-Agent-v1-12345",
     "token": "e3b0c44298fc1c149afbf4c8996fb924...",
     "workspaceRoot": "D:\\work\\my_project",
     "capabilities": ["..."],
     "startedAt": "2026-11-28T12:00:00Z"
   }
   ```

### 2. 接入方式一：直连 Windows 命名管道（Python 完整示例）

```python
import json
import os

# 1. 读取发现清单（此处以便携版为例）
manifest_path = r"D:\Tools\NotePad-LiteIDE\userdata\run\live-agent.json"
with open(manifest_path, "r", encoding="utf-8") as f:
    manifest = json.load(f)

pipe_name = manifest["pipeName"]
token = manifest["token"]
ws_root = manifest["workspaceRoot"]

def rpc_call(pipe, req_id, method, params=None):
    req = {"jsonrpc": "2.0", "id": req_id, "method": method, "params": params or {}}
    pipe.write((json.dumps(req, ensure_ascii=False) + "\n").encode("utf-8"))
    pipe.flush()
    return json.loads(pipe.readline().decode("utf-8"))

# 2. 连接命名管道并执行会话
with open(pipe_name, "r+b", buffering=0) as pipe:
    # 第 1 步：必须先握手
    print("initialize:", rpc_call(pipe, 1, "initialize", {"token": token}))

    # 第 2 步：查看当前打开的标签页与窗口状态
    status = rpc_call(pipe, 2, "ide/status")
    print("ide/status:", status)

    # 第 3 步：读取目标文件（含未保存的编辑器缓冲区）
    target_file = os.path.join(ws_root, "main.cpp")
    read_res = rpc_call(pipe, 3, "editor/read", {
        "path": target_file,
        "line": 1,
        "limit": 50
    })
    rev = read_res["result"]["revision"]

    # 第 4 步：执行局部编辑（带 expectedRevision 防冲突，可一次 Ctrl+Z 撤销）
    edit_res = rpc_call(pipe, 4, "editor/applyEdits", {
        "path": target_file,
        "expectedRevision": rev,
        "edits": [
            {
                "startLine": 1,
                "startColumn": 1,
                "endLine": 1,
                "endColumn": 1,
                "newText": "// Edited by External Agent\n"
            }
        ]
    })
    print("applyEdits:", edit_res)

    # 第 5 步：原子保存到磁盘
    save_res = rpc_call(pipe, 5, "editor/save", {"path": target_file})
    print("save:", save_res)
```

### 3. 接入方式二：通过 `--acp-attach` 无头桥接（Stdio 模式）

若外部 Agent 框架只支持子进程 `stdin/stdout` 通信，可直接启动桥接进程：
```bat
NotePadLiteIDE.exe --acp-attach --pid 12345
```
桥接进程会自动连接对应 `pid` 的命名管道，将 `stdin` 的每行 NDJSON 转发给运行中的 GUI 实例，并将响应从 `stdout` 输出。首条消息仍需发送 `initialize`（携带 `token`）完成握手。

### 4. 非代码方式：在外部 Agent 对话中让 AI 自主探索并操作 IDE

如果你不想自己写任何脚本，只需在外部 AI Agent（如 Antigravity、Claude Code、Codex 等具备终端/脚本执行能力的对话式 Agent）中用**自然语言**告诉它如何找到并连接运行中的 IDE 即可。

#### 操作步骤
1. **在 IDE 中完成一次性开启**：
   * 打开 `工具 → 设置 → AI / ACP`，开启「外部 Agent 前后台活体接口」并允许写入。
   * 打开你的项目文件夹，点击 **`工具 → 信任当前工作区`**。
2. **在外部 Agent 对话框中发送指令**（可直接套用下方提示词模板）：

> **提示词模板（直接复制修改任务即可）**：
>
> “我现在正在运行 NotePad-LiteIDE，并已开启外部 Agent 活体接口（EXT-AGENT-01）。
> 请你通过以下方式自主连接并操作我的 IDE：
> 1. 读取连接清单文件 `<你的清单路径>\run\live-agent.json`（便携版在程序目录 `userdata\run\live-agent.json`，独立版在 `%LOCALAPPDATA%\NotePad-LiteIDE\run\live-agent.json`），获取 `pipeName`、`token` 和 `pid`。
> 2. 通过 Windows 命名管道（或运行 `NotePadLiteIDE.exe --acp-attach --pid <pid>`）以 NDJSON 格式发送 JSON-RPC 2.0 请求，先调用 `initialize` 传入 `token` 握手，再使用 `ide/status`、`editor/read`、`editor/applyEdits`、`editor/save` 等方法。
> 3. **我的任务是**：查看我当前 IDE 里打开的文件，帮我分析并修改其中的问题（修改后先保留在缓冲区，方便我按 `Ctrl+Z` 检查）。”

#### 适用场景示例
* **让 AI 接管当前未保存的草稿**：*“连上我开着的 NotePad-LiteIDE，读取我现在正在编辑的标签页内容，帮我补全注释并直接改到编辑器里。”*
* **让 AI 辅助排查报错**：*“通过 live-agent 接口看看我 IDE 里打开了哪些文件，帮我定位编译报错的地方并修复。”*

### 5. 方法速查表

| 方法名 | 关键参数 | 说明 |
| :--- | :--- | :--- |
| `initialize` | `token` | 建立会话（必需，先于所有方法） |
| `ide/status` | 无 | 获取窗口前后台状态、工作区根、打开标签及 `revision` |
| `editor/open` | `path`, `focusTab?`, `activateWindow?` | 打开文件；受信工作区内不存在则绑定为新空文档 |
| `editor/read` | `path`, `line?`, `limit?` | 读取运行中缓冲区内容与当前 `revision` |
| `editor/applyEdits` | `path`, `expectedRevision`（或 `force:true`）, `edits[]` | 批量局部编辑（UTF-16 列坐标），整批一次撤销，返回新 `revision` 与 `dirty` |
| `editor/save` | `path`, `force?` | 原子写盘（自动创建受信工作区内缺失的父目录） |
| `editor/close` | `path`, `force?` | 关闭标签页（脏缓冲区未 `force` 返回 `-32000`） |
| `fs/read_text_file` | `path`, `line?`, `limit?` | 读取文本内容（受同样大小与路径门禁限制） |
| `fs/write_text_file` | `path`, `content` | 整文覆盖写入（自动打开/新建文档并保存，上限 8 MiB） |

### 6. 注意事项与错误码排查

* **大文件分段读取**：`editor/read` 单帧上限 `4 MiB`、单文件上限 `16 MiB`，大文件请传 `line` + `limit` 分页读取。
* **路径门禁**：所有读写均限制在 `workspaceRoot` 内，且会解析符号链接/联接点，越界一律返回 `-32001`（磁盘零创建）。

| 错误码 | 含义 | 排查与处理方式 |
| :--- | :--- | :--- |
| `-32000` | 权限拒绝 | 检查工作区是否已信任、权限模式是否为 `readOnly`、或关闭脏缓冲区时未传 `force: true` |
| `-32001` | 路径越界 | 目标路径超出 `workspaceRoot`，或经过了指向工作区外的符号链接/联接点 |
| `-32002` | 内容超限 | 读取结果超过 `4 MiB` 帧上限或 `16 MiB` 文件上限，改用 `line` + `limit` 分段读取 |
| `-32010` | 版本冲突 | `expectedRevision` 与当前不匹配，重新 `editor/read` 获取最新 `revision` 后重试 |
| `-32602` | 参数错误 | 缺少必填字段或坐标格式非法 |
| `-32603` | 内部错误 | IDE 内部异常，检查参数合法性 |

---

## 八、个性化设置与高频快捷键

### 1. 设置界面（`工具 → 设置`，共 5 页）
1. **外观与主题**：跟随系统/深色/浅色模式、5 套内置主题、字体、字号、编程连字。
2. **编辑器排版**：自动换行、Tab 宽度、空格缩进、行号、空白字符、缩进参考线、彩虹括号、保存清理行尾空格。
3. **智能感知与会话**：面包屑、文件树、LSP 开关、会话恢复、默认编码/换行符。
4. **工具链与构建**：活动工具链选择与自定义构建预设管理。
5. **AI / ACP**：Agent Profile、权限模式、外部活体接口开关、一键打开 `config.json`。

### 2. 高频快捷键速查
* **文件/窗口**：`Ctrl+N` 新建 | `Ctrl+O` 打开 | `Ctrl+S` 保存 | `Ctrl+W` 关闭标签 | `Ctrl+Tab` 切换标签
* **编辑**：`Ctrl+D` 复制当前行 | `Ctrl+K` 切换注释 | `Alt+↑/↓` 上下移行 | `Ctrl+Z` / `Ctrl+Y` 撤销/重做
* **视图**：`Ctrl+B` 文件树 | `Ctrl+J` 输出面板 | `Ctrl+Shift+A` Agent 面板 | `F11` 专注模式 | `Alt+Z` 自动换行 | `Ctrl++/-/0` 缩放

> 所有快捷键均可在 **`帮助 → 键盘快捷方式`** 中查看并重新绑定。
