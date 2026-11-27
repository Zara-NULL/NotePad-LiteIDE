# NotePad-LiteIDE（NoteIDE）

> Windows Notepad 级极速启动 + 现代轻量化 IDE 核心能力。
> 原生 C++20 Win32 + Direct2D/DirectWrite + 自研 Piece Table + Tree-sitter + 轻量 LSP。

- 项目代号：`NotePad-LiteIDE`（简称 `NoteIDE`），版本 `v1.4.5`（十四次审查：半透明 Mica/DirectComposition 彻底舍弃、符号链接逃逸封堵、UI 线程所有权收口、`-32002` 错码与冲突回滚，双 EXE 减脂 63/64 KB 退出体积红线）
- 目标平台：Windows 10 1903+（Build 18362+）/ Windows 11 x64
- 文档基线：`REQ-NPIDE-001` / `SOW-NPIDE-001` / `SEC-NPIDE-001`；整改基线：`VULN/ADV/RTASK/CR-NPIDE-001`（首期）· `...-002`（二次）· `...-003`（四次）· `REQ/SOW/SEC-NPIDE-UI-001`（GUI 美化专项）· `...-004`（五次）· `...-005`（六次）· `...-006`（七次）· `...-007`（八次）· `...-008`（九次）· `...-009`（十次）· `...-010`（十一次）· `...-011`（十二次）· `...-012`（十三次）· `...-013`（十四次）
- 许可证：MIT（自有代码）＋ 宽松协议第三方组件（见 [docs/SBOM.md](docs/SBOM.md)）
- **洁净室声明**：本项目为独立的洁净室（clean-room）自研实现，仅基于 Windows Notepad 的公开黑盒交互行为与公开 Windows API 构建。未对微软任何闭源二进制进行反编译/反汇编，未提取其代码、图标、XAML 或本地化资源；全部图标与视觉资源均为本项目原创。本项目与 Microsoft 无隶属关系。

---

## 0.0 v1.4.5 十四次审查整改要点（半透明彻底舍弃 + 减脂 + 安全收口）

- **半透明渲染栈彻底移除（`UX-DROP-MICA-01` / `BR-111`）**：删除 `Settings::experimentalMica` 持久化、
  设置页「半透明」开关、`MainWindow::ShouldRequestComposition()`、`WindowChrome` 的
  `DWMWA_SYSTEMBACKDROP_TYPE`/`DWMWA_MICA_EFFECT` 以及 `D2DContext` 的 D3D11/DXGI/DirectComposition
  交换链与预乘 Alpha 通路；回归纯 `ID2D1HwndRenderTarget` 实色渲染，保留暗色标题栏与 Win11 圆角。
  导入表不再含 `d3d11.dll`/`dcomp.dll`/`dxgi.dll`；历史 `config.json` 残留 `"appearance.experimentalMica"`
  键静默忽略（不报错、不回写），`NPIDE_RENDERER` 渲染后端切换已删除。
- **符号链接/联接点逃逸永久封堵（`LIVE-R14-01` / `SR-36`）**：`CanonicalExisting()` 重写为「最长已存在
  祖先回溯 + `GetFinalPathNameByHandleW` 物理解析」，无法解析即 fail-closed（不再回退词法路径）；
  `ResolveWorkspacePath()` 拒绝空 canonical 并返回真实物理路径；保存前逐级创建父目录且**每级重建后
  复核 canonical 边界**（防 TOCTOU）。工作区内指向工作区外的 junction × 4 方法 × 4 路径共 16 次请求
  实测全部 `-32001` 且工作区外零创建。
- **UI 线程唯一执行（`LIVE-R14-02` / `SEC`）**：`queueUiTask()` 删除「队列满（>=4096）即在后台工作线程
  内联执行 UI 回调」的竞态分支；仅 UI 线程可同步执行，其它线程一律入队 + `PostMessage` 唤醒；普通状态
  刷新走可合并低优通道（饱和时最新覆盖旧），活体桥关键任务永不丢弃。4 线程并发注入 5,200 任务实测
  0 丢失、0 非 UI 线程执行、ASan 0 报告。
- **交互精度与协议边界（`LIVE-R14-03/04/05`）**：关闭最后一个标签页不再 `::SetFocus` 抢焦点；单文件
  启动识别项目根后自动重启活体桥；`readFile` 的 `>16 MiB` 与 `4–16 MiB` 两档均在**拷贝/读盘前**以
  `-32002` 拒绝（零冗余大块分配）；`expectedRevision` 冲突自动回滚本次开出的未修改标签；状态栏
  `（可 Ctrl+Z 单步撤销）` 提示单点拥有、不再被覆写；manifest PID 改 `std::from_chars` 防溢出，
  `Stop()` 先 `SecureZeroMemory` 擦除会话令牌。
- **减脂达标（`RULE-PERF-SIZE-01` / `RAC-106`）**：内嵌 tree-sitter 查询与声明式语法 JSON 改为构建期
  LZMS 压缩 + 运行时首次使用懒解压（payload `91,474 B → 19,140 B`，`.rdata -70.8 KB`），双 EXE 相对
  `v1.4.4` **净缩小 63.0 / 64.0 KB**：standalone `6,354.5 KB`（余量 **145.5 KB**）、portable
  `6,369.5 KB`（余量 **130.5 KB**），彻底退出「贴红线」状态；前置预审见
  [docs/PERF-SIZE-AUDIT.md](docs/PERF-SIZE-AUDIT.md)。
- **验证**：Debug / Release / ASan-RelWithDebInfo 三配置 ctest **14/14 目标 100% PASS**；Release
  **759 用例 / 1,717,943 断言**（含 fuzz 727,934 随机断言与 bench）；冷启动 8 次中位 **94.6 ms**（8/8 < 150 ms）；
  导入表 15 个 DLL、`d3d11/dcomp/dxgi` 与网络 DLL 命中 0；打包产物 E2E 由 `tools/live_agent_e2e.sh` 覆盖。

> 验收矩阵见 [docs/ACCEPTANCE.md](docs/ACCEPTANCE.md) §2（`RAC-106`–`RAC-111`），
> 体积/性能预审与实测回填见 [docs/PERF-SIZE-AUDIT.md](docs/PERF-SIZE-AUDIT.md)。

## 0.0a v1.4.4 十三次审查整改要点（历史里程碑）

- **数据正确性**：修复 UTF-16 列偏移翻倍（`byte = cursor`），ASCII/中文/Emoji 从第 5 列起编辑逐位精确；
  `kLiveAgentEndOfDocument` 映射文末，`fs/write_text_file` 整文覆盖 0 旧末行残留。
- **未打开/新建文件**：`applyEdits`/`fs/write_text_file`/`saveFile` 自动打开未打开文件，并可在受信工作区
  新建文件（自动递归创建子目录），保持单步 `Ctrl+Z` 事务。
- **协议契约**：`ide/status.openTabs` 返回 `{uri,path,revision,dirty,languageId}` 对象数组，无活动标签
  `activeTab:null`，脏关闭返回 `-32000`（`dirty buffer` 前缀）。
- **内存安全**：`RunHostTask` 全值捕获 + `ResultState/abandoned`（30s 超时/Stop 退栈后迟到任务安全丢弃）；
  `--acp-attach` writer 状态装箱 `shared_ptr` + 可取消读（50 轮 stdin EOF + 5 轮主窗先消失 0 UAF）。
- **安全门禁**：未受信工作区/`readOnly` 100% 拒绝；默认 `confirmWrite=true` 时非交互通道只读、
  `confirmWrite=false` 才可写（fail-closed，需求单语义）；管道首实例独占 + `D:P(A;;GA;;;OW)`，DACL 失败
  即 Start 失败；令牌 size_t 比对 + 擦除 + manifest 身份校验。
- **后台非模态**：静默原语 `openFileQuietly/saveTabQuietly/closeTabQuietly` 0 MessageBoxW、不抢焦点不切
  标签；最小化后台编辑实测可行。
- **生命期/DoS/收口**：切目录重建桥、关文件夹/退出先停桥；17 MiB 文件 15 ms 预检拒读；超 4 MiB 响应保留
  原 id；EOF 纯追加触发 `notifyChange`；`queueUiTask` 不再静默丢任务。
- **验证**：三配置 ctest 14/14、Release 752 用例/1,717,757 断言、ASan 0 告警；双包 6,417.5/6,433.5 KB
  （余量仅 82.5/66.5 KB，已贴红线）；冷启动 8 次中位 114.4 ms（1 次 169.2 ms 环境抖动，如实披露）；
  新增 `tools/live_agent_e2e.sh` 对打包 EXE 全链路 E2E **ALL PASS**。

> 验收截图见 `docs/screenshots/v144-*.png`；整改记录见 [docs/REMEDIATION-REPORT.md](docs/REMEDIATION-REPORT.md) §17，
> 验收矩阵见 [docs/ACCEPTANCE.md](docs/ACCEPTANCE.md) §2（`RAC-100`–`RAC-105`）。

## 0.0.1 v1.4.3 十二次审查要点（历史里程碑）

- **ACP 环境变量隔离**：改程序路径（键入/粘贴/浏览/下拉切换）即清 `selectedProfile`，`Launch()` 双因子
  （索引 + `EqualI(program)`）校验，旧档案 `env` 不再注入新程序；`(program,argumentsText)` 精确匹配
  savedProfiles（截图与端到端断言）。
- **MSVC 链接参数迁移修正**：`/IMPLIB:`/`/INCREMENTAL`/`/DEFAULTLIB:`/`/DYNAMICBASE`/小写 `/debug`
  等完整开关优先识别并归入 `extraLinkFlags`，不再被 `/I`、`/D` 规则误吞。
- **核心竞态与 TOML 边界**：`LspClient` decoder 复位入锁、`initializeId` 原子化且读线程启动前写入；
  TOML 表头引号感知（`["a.b"]`/`[["a.b"]]` 正确，`["a","b"]`/`["]` 拒绝）。
- **Agent 面板与 QuickJump**：失败诊断 exit code/stderr 各 1 次、长路径框首击光标不偏移；QuickJump
  可见时消费 IME 起止并锚定候选窗到过滤框光标，不再跳回编辑器。
- **EXT-AGENT-01 外部 Agent 前后台活体接口（新）**：默认关闭的 owner-only Named Pipe（256-bit 令牌、
  原子 manifest、4 MiB 帧、initialize 门禁），外部程序可读/写**活体缓冲**、`expectedRevision` 冲突检测、
  整批单步 `Ctrl+Z` 撤销；GUI 最小化/失焦时仍可编辑且从不抢焦点；`--acp-attach [--pid N]` stdio 桥接；
  设置页「AI / ACP」开关 + 实时连接信息（打包实测 direct/attach/后台三链路）。
- **发行洁净与 Track B 归档**：`dist/**` 零 `userdata/`、脚本零私人 VS 路径/版本单一来源、集成矩阵含
  `npide_acp_obj`；Track B `CANCELLED`（rs 目录只读保留）。
- **验证**：三配置 ctest `14/14`、Release 726 用例/1,717,296 断言、ASan 0 告警；双包 6,370.5/6,386 KB
  （≤6,500 KB，余量 114–129.5 KB，已逼近）；冷启动 5 次 118.3–149.6 ms（最高距门禁 0.38 ms，擦线）。

> 验收截图见 `docs/screenshots/v143-*.png`；整改记录见 [docs/REMEDIATION-REPORT.md](docs/REMEDIATION-REPORT.md) §16，
> 验收矩阵见 [docs/ACCEPTANCE.md](docs/ACCEPTANCE.md) §2（`RAC-93`–`RAC-99`）。

## 0.0.2 v1.4.2 十一次审查要点（历史里程碑）

- **ACP 对话多行截断根治**：DirectWrite 测高与绘制统一使用 `SetWordWrapping`，长绝对路径/多段回复按实测
  行高完整撑开，下一条消息不再被腰斩压盖（截图 `v142-agent-demo.png`）。
- **非信任 Agent 失败可诊断**：ACP stderr 尾部（≤2 KiB 脱敏）+ 退出码全链路透出到失败卡片；TrustPolicy
  改 `shared_ptr` 按值持有消除悬空指针；档案级受控环境变量（屏蔽 PATH/SystemRoot 等核心项）；空工作区
  给出中文操作引导。
- **工具链管理器 7 项 `▼` 真下拉**：C/C++ 标准、优化、警告、调试符号、子系统、工具链均弹出顶层菜单
  （自动上翻/钳位、>8 项滚动、✓ 当前项），支持 Tab/Space/Enter/Up/Down/Esc 键盘；空 toolchainId 显示
  「跟随活动工具链  ▼」；菜单打开时滚轮独占（截图 `v142-toolchain-fieldmenu-popup.png`）。
- **Agent 面板精修**：Profile 下拉三列无重叠 + 真实 L1/L2/L3 徽章、长路径点击光标无偏差、权限按钮
  完整显示、崩溃熔断按程序持久 3 次并支持手动重置。
- **核心竞态与迁移**：LSP 进程代次模型消除 stop/start 窗口的滞后 onExit 误判/虚增熔断；`/LIBPATH:` 正确
  归入 libraryDirs；纯插入撤销不再错锚折叠首行；空占位 Snippet 首个 Tab 可逐位跳转；QuickJump 与
  ToolchainDialog 的 UTF-16 代理对与 IME 输入统一修复。
- **发布卫生**：`dist/**` 零 `userdata/`、`ACCEPTANCE` 无占位符、`verify_all.sh`/`integration_check.sh`
  与 `package.ps1` 零私人 VS 路径、版本单一来源（CMakeLists）、SBOM 打包前重生成断言。
- **体积/测试**：双包 6,280.5 KB / 6,296 KB（≤6,500 KB，余量 ≥204 KB）；三配置 ctest 13/13、Release
  696 用例/1,716,540 断言、ASan 0 告警；`npide_bench` 三配置 PASS。
- **Track B（Rust + gpui v2.0.0）**：T4.1 PoC 因体积/冷启动/内存三项红线未通过而停闸，经用户裁决
  **`CANCELLED` 全线终止**（`NotePad-LiteIDE-rs` 仅只读保留，不再构建/探索）；`v1.4.3` 起 C++ 主线为唯一
  持续演进路径。

> 验收截图见 `docs/screenshots/v142-*.png`；整改记录见 [docs/REMEDIATION-REPORT.md](docs/REMEDIATION-REPORT.md) §15，
> 验收矩阵见 [docs/ACCEPTANCE.md](docs/ACCEPTANCE.md) §2（`RAC-84`–`RAC-91`）。

## 0.0.3 v1.4.1 十次审查要点（历史里程碑）

- **工具链管理器预设下拉与表单可用化**：预设下拉改为顶层覆盖绘制（永不与底部动作按钮同层竞争），
  空间不足自动向上展开，超过 8 个预设可滚轮/方向键滚动选择；二次点击关闭、点外不穿透、无双悬停；
  17 个字段可连续输入（含空格/引号），重命名实时可见可粘贴，设置页切换自定义预设不再被回弹成内置预设。
- **ACP 系统级自动嗅探与 Windows `.cmd` 直启**：新增零网络的 `AcpDiscovery`，自动发现本机已安装/已配置
  的 ACP Agent（Claude Code、Gemini CLI、Codex、OpenCode、Goose、Qwen、Kiro 等内置模板 + `%APPDATA%`
  用户档案 + `~/.acp` + Zed `agent_servers`/`external_agents` + PATH/npm/pnpm/bun/cargo/scoop/WinGet），
  每条候选标注 L1/L2/L3 与可用性；npm 安装的 `.cmd/.bat` 经共享 `BatchShimResolver` 静态转 `node.exe`
  直启（绝不执行 cmd.exe），L3 路径必须二次确认后才允许启动，浏览框默认可见 `.exe/.cmd/.bat`。
- **Agent 助手栏快捷设置与输入隔离**：顶部新增 Profile 下拉/刷新探测/保存删除/权限模式（逐次审批/只读）/
  允许终端/清空对话，配置持久化到 `config.json` 的 `"acp"` 节点；连接后会话胶囊与断开/新会话分离无重叠，
  运行中取消按钮独立可见，收起面板不再强杀会话；新增显式焦点归属——点回编辑器可正常输入，`Ctrl+A/C/V/X`、
  中文 IME、Emoji 全部路由进面板输入框且**不会误改源码**，消息折行用 DirectWrite 精确排版。
- **快速转跳弹窗双栏不再重叠**：左栏文件名保底 42% 宽度，右侧路径严格从标签右侧 12 DIP 起并以省略号裁剪，
  彻底消除“右侧绝对路径倒灌压盖文件名/图标”的旧缺陷；候选带 `:行号` 与工作区相对目录，滚轮可滚动列表，
  中文关键字退格按整码点处理。
- **崩溃与生命周期止血**：TOML 非法时间串（如 `12:xx`）不再越界读崩溃；`LspClient` 异步回调改
  `shared_ptr/weak_ptr` + 代次校验，ASan 下 1000 次启停 0 UAF；LSP 熔断计数跨客户端重建持久（连续 3 次
  崩溃才熔断、仅手动重置），无文档重启不再绕过未信任工作区；语法表加载的全局诊断指针原子化。
- **供应链与发布卫生**：修复 SBOM 生成器 `IFS=` 回归——`docs/SBOM.md` 与 `dist/SBOM.md` 的 21 组件
  版本/许可证/16 位 SHA256 全部非空、0 CRLF、0 `MISSING`；打包前强制清空 `dist/`、重新生成 SBOM 并断言，
  仓根无临时产物/废弃脚本，脚本零私人路径，`dist/**` 零 `userdata/`。
- **体积**：双包 `6,240.0 KB`（standalone）/ `6,254.5 KB`（portable），仍 ≤6,500 KB 门禁；对 UI/ACP/
  toolchain/security/platform 采用 `/O1 /Os /Gy`（编辑核心/解析仍 `/O2` 守住性能门禁），并为后续功能留出
  约 245 KB 余量。

> 验收截图见 `docs/screenshots/v141-*.png`；整改记录见 [docs/REMEDIATION-REPORT.md](docs/REMEDIATION-REPORT.md) §14，
> 验收矩阵见 [docs/ACCEPTANCE.md](docs/ACCEPTANCE.md) §2（`RAC-71`–`RAC-83`）。

## 0.0.4 v1.4.0 九次审查要点（历史里程碑）

- **折叠后滚屏白屏根治（P0）**：拆分“视觉行索引”与“文档逻辑行号”，12 处绘制/布局路径不再二次映射；
  折叠后滚屏 200+ 行零白屏（截图 `v140-fold-collapsed-scrolled.png` 经像素门禁）。同时修复右移越过折叠
  死锁、多行替换折叠补偿错位、分析结果为空时残留旧折叠。
- **TOML 1.0 全链路**：查询只给键节点上色，四处扫描器统一 `'…'`/`'''…'''` 无转义、`"""…"""` 转义与
  4–5 引号收尾、字符串外任意 `#` 注释、quoted key/inline table/ISO 日期/`inf`；`[table]`/`[[array]]`
  真正入栈可折叠，不再误报 C 语言 `;` 诊断；无后缀片段准确识别 Toml（`[core]` 仍 Ini）。
- **LSP 真正可用**：`ProcessRunner` stdout 改单消费者保序泵（修复 >16 KB 回包乱序导致的全部超时）、
  `"id": 0`/字符串 id 均为请求、rootUri/workspaceFolders 时序、Windows 用户工具根与 ACL 分级、
  白名单环境透传、4 GB Job 内存上限、servers.json 内嵌回退；状态机幂等/可重连/补 didSave，
  状态栏点击打开逐语言 LSP 诊断面板（手动选择服务器路径/重启/重置熔断）。
- **自定义多编译预设**：`BuildPreset` 17 字段结构化配置（标准/优化/警告/调试符号/宏/头库目录/链接库/
  额外参数/输出目录名/运行实参/工作目录/环境/子系统），原子持久化与旧配置迁移；GCC/Clang `-l/-L`
  置于源文件之后（修复 `-lwinmm` 未定义）、参数指纹保证 A→B→A 必重编；工具链对话框内新增/克隆/
  重命名/删除与字段化编辑，切换预设不覆写已存细节。
- **ACP 双模（Agent Client Protocol）**：新增非 UI 模块 `src/acp`（零网络、零 Shell、NDJSON stdio）。
  模式 A：IDE 驱动外部受信 Agent，`fs/write_text_file` 经权限卡（红绿 diff、默认取消、单步撤销）；
  模式 B：`--acp-server` 无头被外部 Agent 驱动，提供工作区读写/诊断/符号/受信构建，越权统一 `-32001`。
- **UI 收尾**：TabBar 越界悬停清理与垂直分窗、窗口缩放滚动钳位、`v` 切页退出设置页；快捷键 0 键帽
  `Ctrl+0`、冲突按键方向与视觉一致、QuickFix 显式触发源不再吞首击；字体选择记忆系统等宽字体、
  字体弹层上弹不遮输入框；`gutterActiveForeground` 主题保底。
- **交付卫生与门禁**：SBOM 去除 CRLF 撕裂、根目录临时目录/草稿脚本清理、打包烟测使用独立配置目录
  （`dist/**` 零 `userdata/`）；`npide_bench` 改为宿主自适应下限并通过三配置（Debug/Release/ASan）
  **13/13 目标 100%**，ASan 0 告警。

> 验收截图见 `docs/screenshots/v140-*.png`；整改记录见 [docs/REMEDIATION-REPORT.md](docs/REMEDIATION-REPORT.md) §13，
> 验收矩阵见 [docs/ACCEPTANCE.md](docs/ACCEPTANCE.md) §2（`RAC-61`–`RAC-70`）。

## 0.0.5 v1.3.0 体积治理与交互重构要点（历史里程碑）

- **体积回落约 71%**：程序由 `21,030 KB` 降至 **`6,165.5 KB`（standalone）/ `6,186.5 KB`（portable）**（≤ `6,500 KB` 门禁）。做法是把 17 门
  Tree-sitter 语法的大型解析表从 `.rdata` 移出为构建期压缩负载，运行期首次使用时解压进 `malloc` 堆块（不是 `.bss`），构建期用文档化 Windows Compression API（LZMS）
  压缩后内嵌，运行期**首次使用某语言时一次性解压进堆块**（最慢 C# `8.6 ms`，预算 30 ms），字节级还原，
  解析/高亮/折叠/索引行为零差异；单 EXE 零外部 DLL，PE 加固（CFG/ASLR/DEP/`/GS`）全 PASS。
- **真实代码折叠**：`DocumentAnalyzer` 为全部 17 门语法（含词法降级语种）产出折叠区间，编辑器行号槽
  出现展开/收起箭头，左键真实折叠隐藏代码块并在行末显示 `⋯ N 行` 摘要，光标移动自动绕行。
- **可配置快捷键**：`帮助 → 键盘快捷方式` 打开自绘 ANSI-104 键盘图：按修饰过滤、点键帽筛选命令、
  双击录制新组合键、冲突提示“替换/保留”、`Backspace` 解绑、一键恢复默认；绑定持久化到 `config.json`
  并以稳定命令 ID 编解码，重启后仍生效（`Alt+F12`/`Alt+←`/`Alt+→` 等原先硬编码热键已纳入统一表）。
- **设置页字体真下拉**：DirectWrite 枚举本机等宽字体（推荐 8 款置顶 + 其余系统等宽 + 自定义字族），
  点击在控件下方真实弹出可选列表，选中即时应用并落盘。
- **多标签栏重构**：溢出时右侧常驻 `<`/`>`/`v` 控制区（不再误拖窗口、不再压字/穿透），`maxScroll`
  完整、滚轮步进 72 DIP、新建/切页自动滚入，`v` 打开“全部标签”下拉一键直达。
- 附带修复：`Ctrl+.` Quick Fix 首击吞失、设置页开启时分割线/标签拖拽卡死、主题背景/行槽/光标 alpha
  兜底、构建预设切换落盘、`,` 触发参数签名、`->` 成员补全、`Alt+←/→` 导航栈、Snippet 多占位存活、
  注释/字符串内同名符号不再误高亮、Windows 多语言 LSP 探测与协议时序。

> 验收截图见 `docs/screenshots/v130-*.png`；整改记录见 `docs/REMEDIATION-REPORT.md` §12，
> 验收矩阵见 `docs/ACCEPTANCE.md` §2.1（`RAC-51`–`60`，历史归档）。

## 0.1 v1.1.0 GUI 美化要点（历史里程碑）

- **视觉系统**：Theme v2 四级表面色阶（base/raised/elevated/overlay）+ 内高光描边 + 焦点环 + L1/L2/L3
  信任徽章色；内置 5 套原创主题（Notepad Light / IDE Dark / Soft Slate Dark / Warm Paper Light /
  High Contrast），外部主题 512 KB/文件数/Alpha/对比度安全钳位。
- **全自绘 chrome**：Win11 融合圆角标签卡、`ThemedPopupMenu`（顶部 8 菜单 + 标签/编辑右键 + 状态栏
  编码/行尾/语言 + Quick Fix 全量替换，公开 DWM 圆角 + D2D，无 uxtheme 私有序号）。
- **图形化设置**：`工具→设置…` 打开嵌入式“设置”选项卡（外观与主题/编辑器排版/智能感知与会话/
  工具链与构建 4 子页，主题色卡 + 关键词过滤 + `打开 config.json`），控件修改即时原子写盘并热应用。
- **欢迎页与工作区**：空态欢迎页（品牌徽标 + 快捷卡 + 最近文件 + 快捷键）；侧栏/底板可拖拽并记忆；
  文件树缩进参考线/选中强调条/构建目录灰显/右键菜单；底部面板“输出/问题/搜索结果”3 子选项卡
  （ANSI 剥离、语义着色、过滤药丸、错误码胶囊、命中高亮与折叠）。
- **浮层与对话框**：工具链管理器 3 子区全主题化自绘；查找替换条、QuickJump 4 模式、IntelliSense
  类型徽章/前缀高亮/`1/N` 底栏；`IFileOpenDialog` 现代目录选择 + `ModalCard`（转到行/关于/快捷键/
  红绿 Quick Fix diff，默认安全焦点“取消”）。
- **视口与状态栏**：叠加式细滚动条（4↔10 DIP，可切回常驻）、Gutter 当前行高亮/悬停折叠箭头、
  平滑波浪线 + 诊断悬停卡、L1/L2/L3 安全圆点、构建脉冲、主题化 Tooltip。
- 验收截图见 `docs/screenshots/v110-*.png`；整改记录见 `docs/REMEDIATION-REPORT.md` §8，
  验收矩阵见 `docs/ACCEPTANCE.md` §1.3（`GUI-AC-01`–`12`）。

## 0 文档索引

| 文档 | 内容 |
|---|---|
| [docs/REMEDIATION-REPORT.md](docs/REMEDIATION-REPORT.md) | 首期审查 19 项问题（`VULN`/`UI-DEF`/`DEV`）逐条整改记录与回归证据 |
| [docs/ACCEPTANCE.md](docs/ACCEPTANCE.md) | 验收矩阵 `AC-01`~`AC-16` / `RAC-01`~`RAC-14`、安全对抗 `SV-01`~`SV-14`、测试规模与已知偏差 |
| [docs/BENCHMARK.md](docs/BENCHMARK.md) | 冷启动/内存/编辑内核/构建引擎实测数据与复现命令 |
| [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) | 分层架构、模块依赖、数据流、线程模型与安全边界（mermaid） |
| [docs/SEC-CODE-AUDIT.md](docs/SEC-CODE-AUDIT.md) | 红线 `RED-01`~`RED-12` 全仓库静态审计（含 file:line 证据）与安全门禁对照 |
| [docs/SBOM.md](docs/SBOM.md) | 第三方依赖版本/SHA256/许可证准入清单 |
| [docs/CORE-PERF.md](docs/CORE-PERF.md) | PieceTable 行索引优化与 100 MB 大文件实测 |
| [docs/BUILD-PERF.md](docs/BUILD-PERF.md) | 零 `vcvars` 缓存直注 vs 传统基线对比实测 |
| [docs/LSP-VERIFICATION.md](docs/LSP-VERIFICATION.md) | mock LSP 协议/熔断/进程清理端到端验证 |
| [docs/PERF-SIZE-AUDIT.md](docs/PERF-SIZE-AUDIT.md) | v1.4.5 修订前置体积/性能预审（`RULE-PERF-SIZE-01`）与实测回填 |

![深色主题与多语言语法高亮](docs/screenshots/v144-demo-cs.png)

> v1.4.4 实机截图（Soft Slate Dark 主题、自绘标签/面包屑、C# 语法高亮、可折叠行号槽、状态栏）。
> 像素级校验（`tools/check_highlight_colors.py`）与全部视觉证据见 `docs/ACCEPTANCE.md` §2。

---

## 1 核心特性

| 支柱 | 能力 |
|---|---|
| **Notepad 行为基线** | 多标签、毫秒级冷启动、多编码/换行符无损探测、100 MB 大文件秒开、未保存草稿会话恢复、暗色标题栏 + Win11 圆角、PerMonitorV2 HiDPI、完整中文 IME 组字 |
| **代码高亮、折叠与面包屑** | 17 门 MIT Tree-sitter 增量语法高亮（C/C++/Lua/JSON/CMake/Markdown/PowerShell/Batch + Python/Go/C#/Bash/Rust/JS/TS/YAML/TOML）与 22 套声明式规则补齐 Shell/SQL/HTML/XML/CSS/Java/INI/Makefile/Dockerfile；真实可点击代码折叠（`⋯ N 行` 摘要、光标绕行）、彩虹括号、双段面包屑（路径 + AST 符号作用域）与弹出快跳 |
| **自动纠错与补全** | Tree-sitter `ERROR`/`MISSING` 实时语法诊断、L0 安全微纠错（智能括号闭合/缩进）、L1 Quick Fix（缺分号/缺 `end`/JSON 修复，全部可单步撤销）、本地 `< 30 ms` 补全 + Snippet、LSP 语义补全合并 |
| **上下文关联** | 受控项目根嗅探（≤ 5 层、Symlink 环路熔断）、`#include`/`require` 自动关联主机标准库与 SDK、后台轻量符号索引（`F12` 定义/引用/大纲/全局符号）、编辑区同名符号读写高亮/悬停卡/签名/CodeLens/Peek/Ctrl+Click；**全部快捷键可在 `帮助 → 键盘快捷方式` 中自定义并持久化** |
| **编译器嗅探与构建** | 多源并发探测 MSVC（`vswhere`+SDK）、Clang/LLVM、MinGW-w64/GCC、Lua 工具链、CMake/Ninja/MSBuild 及多语言运行时；工具链快照缓存 + 内存环境块直注（跳过 `vcvars`）、零 Shell `CreateProcessW` + Job Object 隔离、并行编译、错误行点击跳转、F7 编译 / F5 编译运行 |
| **渐进式双态** | 单文件极简 Notepad 态 ⇄ 工作区轻量 IDE 态平滑展开，状态栏与侧栏按需出现 |
| **安全与隐私** | 100% 离线零遥测、`asInvoker` 标准用户、工作区零信任（Workspace Trust）、编译器三级路径信任（L1/L2/L3）、零全局环境变量与注册表写入 |

---

## 2 构建（离线、可复现）

### 2.1 环境要求

| 组件 | 版本 | 说明 |
|---|---|---|
| Windows | 10 1903+ / 11 x64 | 当前 CI 基线 Windows 11 `10.0.26200` |
| Visual Studio | 2026（MSVC 14.51+，含 Windows SDK 10.0.26100） | 亦兼容 VS 2022（MSVC 14.3x） |
| CMake | ≥ 3.24（VS 内置 4.3.1 已实测） | `CMakePresets.json` 锁定 |
| Python | 3.8+（仅构建期） | v1.3.0 起用于生成解析表压缩负载（`tools/gen_grammar_*.py`，只用标准库）；`-DNPIDE_PYTHON=<path>` 可显式指定，`-DNPIDE_GRAMMAR_COMPRESS=OFF` 可退回直出模式 |
| 系统 API | Windows 8+ 自带 `Cabinet.dll` | 运行期首次解压解析表使用文档化 Compression API（LZMS；Windows 10 1809+）；系统组件，不随包分发、不新增 DLL |
| 其它 | 无 | 全部依赖已 vendor 于 `third_party/`，**断网可构建**（Python 除外） |

### 2.2 一键构建与测试

```bash
# 在仓库根目录（Windows Git Bash）。脚本通过官方 vswhere.exe 自动探测本机
# Visual Studio 版本（VS 2019/2022/2026）与 CMake，不硬编码任何路径。
tools/build.sh debug        # Debug 配置 + 构建 + 全量单测
tools/build.sh release      # Release（/MT /O2 /GL /LTCG，便携布局）
tools/build.sh standalone   # 严格单 exe 产品（主题/语法全内嵌）
tools/build.sh portable     # 便携绿包产品（外置 themes/ 可覆盖）
tools/build.sh asan         # AddressSanitizer（Fuzz/单测）
```

等价的显式命令（`CMakePresets.json` 不含生成器，由脚本/CI 传入检测到的 `-G`）：

```bash
VS_GEN="Visual Studio 18 2026"     # 由 vswhere 探测：VS2026 / VS2022 / VS2019
cmake --preset windows-x64-debug -G "$VS_GEN"
cmake --build build/debug --config Debug --parallel
ctest --test-dir build/debug -C Debug --output-on-failure
```

产物：`build/debug/Debug/NotePadLiteIDE.exe`、`build/release/Release/NotePadLiteIDE.exe`。

最终一轮测试结果（2026-11-27，v1.4.5）：Debug / Release / ASan-RelWithDebInfo 三配置
**14/14 测试目标 100% 通过**（`docs/evidence/v145_ctest_*.log`，Release 94.5 s / Debug 122.7 s /
ASan 134.0 s）。Release 下单元/UI/ACP/工具链/bench 共 **759 个用例、1,717,943 条断言**（PieceTable 随机一致性
对照占 96.8 万条，fuzz 6 用例 727,934 条随机断言）。ASan 0 告警，Release `/W4` 零警告。
详细数字见 `docs/ACCEPTANCE.md` §6（以该表为准）。

> **体积门禁**：发布产物 `NotePadLiteIDE.exe` 必须 ≤ `6,500 KB`（`SIZE-R8-01`）。该门禁同时由
> `tests/ui/ui_binary_size_test.cpp`（Release 断言）、`tools/package.ps1`（打包前后双校验）与
> `tools/verify_v145.sh` 强制执行。实测 v1.4.5：standalone `6,354.5 KB`（余量 145.5 KB）/ portable `6,369.5 KB`（余量 130.5 KB），双 EXE 相对 v1.4.4 净缩小 63.0/64.0 KB。

### 2.3 双形态打包（Q-05 / `NPIDE_STANDALONE_EMBED_ONLY`）

两种产物由**不同编译开关**生成，二进制哈希不同：

| 产物 | 构建预设 | 特性 |
|---|---|---|
| 严格单 `.exe` 独立版 | `release-standalone` | `NPIDE_STANDALONE_EMBED_ONLY=ON`：主题/语法资源静态内嵌，忽略外部 `themes/`；目录内只有 exe + 文档 |
| 便携绿包版 | `release-portable` | 关闭内嵌模式：优先加载同级 `themes/*.json` 并热覆盖内置主题；含 `portable.flag`，数据写入 `./userdata/` |

```powershell
powershell -ExecutionPolicy Bypass -File tools/package.ps1
```

`tools/package.ps1` 通过 `vswhere.exe` 动态定位 Visual Studio 生成器、`cmake.exe` 与 `dumpbin.exe`，
输出 `dist/`：两个独立目录与 zip、`SHA256SUMS.txt`、`PACKAGING-SUMMARY.txt`、
`PE-HARDENING-REPORT-{standalone,portable}.txt`（系统 DLL 白名单过滤 + `/loadconfig` 校验 `/GS` 与 CFG）、
`SIZE-AND-CLEANLINESS-REPORT.txt`（双包 EXE ≤ 6,500 KB 门禁 + 解压目录零 `userdata/`/日志残留）。

清理开发中间产物（构建树/日志/下载缓存/测试残留）可用：

```powershell
powershell -ExecutionPolicy Bypass -File tools/clean_workspace.ps1 -KeepBuild
```

### 2.4 目录结构

```text
NotePad-LiteIDE/
├── CMakeLists.txt / CMakePresets.json
├── cmake/                  # 依赖锁定、语法查询嵌入、安全编译策略、架构边界检查
├── third_party/            # 离线 vendor（tree-sitter + 17 语法、json、Catch2、PCRE2）
├── resources/              # app.manifest（asInvoker/PerMonitorV2）、app.rc、原创图标、主题
├── src/
│   ├── core/               # 零 UI 依赖：UTF 编解码、PieceTable、编码探测、配置、会话
│   ├── editor/             # 文档模型、撤销事务、视图几何、查找替换
│   ├── intelligence/       # Tree-sitter、诊断、微纠错/QuickFix、补全、上下文、符号索引、LSP
│   ├── toolchain/          # 多源嗅探、快照缓存、环境直注、零 Shell 构建、输出解析
│   ├── security/           # Workspace Trust、L1/L2/L3 信任、路径护栏、脱敏日志、熔断阈值
│   ├── grammar_rt/         # v1.3.0：内嵌解析表懒解压运行时（Windows Compression API）
│   ├── platform/           # Win32 封装：原子写盘、文件监听、JobObject 进程、IMM32、DPI
│   ├── ui/                 # 仅此处允许 D2D/DWrite/DWM：主窗、标签、视口、面包屑、面板
│   └── app/                # wWinMain、命令行、单实例 IPC、服务装配
└── tests/                  # unit / ui / tables(压缩表) / security(SV 对抗) / fuzz / bench
```

> **架构铁律（NFR-09）**：`core/editor/intelligence/toolchain/security` 物理禁止引用 `ui/`、`d2d1.h`、`dwrite.h` 或窗口句柄创建代码；该规则由 `cmake/BoundaryCheck.cmake` 在 configure 阶段强制校验，单元测试工程不链接 Direct2D。

---

## 3 使用说明

### 3.1 命令行

```text
NotePadLiteIDE.exe [选项] [文件|目录|文件:行:列 ...]

  file.cpp:42:10     打开文件并定位到第 42 行第 10 列（1-based）
  <目录>             以工作区模式打开文件夹
  -n, --new-window   强制新窗口
  --profile <name>   使用指定工具链预设
  --safe-mode        安全模式：不嗅探工具链、不启动 LSP、不索引
  --portable         强制便携模式（数据写入 exe 同级 userdata/）
  --smoke <ms>       [自检] 建窗渲染指定毫秒后退出
  --benchmark        [自检] 无窗口性能基准，输出启动/内存指标
  --open-settings / --open-shortcuts / --open-panel <p> / --open-find / --open-toolchain
                     [截图/调试] 启动后自动打开对应界面
  -v, --version      版本信息
  -h, --help         帮助
```

### 3.2 快捷键

| 快捷键 | 功能 | 快捷键 | 功能 |
|---|---|---|---|
| `Ctrl+N` / `Ctrl+O` / `Ctrl+S` | 新建 / 打开 / 保存 | `F7` | 编译当前文件 |
| `Ctrl+Shift+S` | 另存为 | `F5` | 编译并运行 |
| `Ctrl+W` / `Ctrl+Tab` | 关闭标签 / 切换标签 | `Ctrl+.` | Quick Fix（灯泡） |
| `Ctrl+F` | 查找 | `F12` | 跳转定义 |
| `Ctrl+G` | 跳转行 | `Shift+F12` | 查找所有引用 |
| `Ctrl+Z` / `Ctrl+Y` | 撤销 / 重做 | `Ctrl+Shift+O` | 当前文件大纲 |
| `Ctrl+滚轮` / `Ctrl++` / `Ctrl+-` | 缩放 | `Ctrl+T` | 工作区符号快搜 |
| `Ctrl+Shift+F` | 工作区全局搜索 | `F11` | 专注模式（隐藏辅助栏） |
| `Ctrl+B` | 展开/收起侧栏 | `Ctrl+Shift+B` | 显示/隐藏面包屑 |
| `Alt+F12` | 预览定义（Peek） | `Alt+←` / `Alt+→` | 导航后退 / 前进 |
| `Ctrl+Shift+A` | Agent 助手面板（ACP） | `Ctrl+0` | 重置缩放 |
| `Ctrl+H` | 替换 | `F10` | 键盘打开菜单栏 |

> v1.4.0 起 `Ctrl+Shift+A` 打开 ACP Agent 助手面板（可重绑）；快捷键**可自定义**：
> `帮助 → 键盘快捷方式` 打开键盘图，点键帽筛选、双击命令录制新组合键
> （`Backspace` 解绑、`Esc` 取消），冲突时可选“替换原绑定”或“保留”，支持一键恢复默认；改动即时生效
> 并写入 `config.json`（`keybindings` 稳定命令 ID 映射），重启后保留。

### 3.3 双态布局

- **单文件 Notepad 态**：打开单个文本/源码文件时只呈现 标签栏 + 轻量菜单 +（代码文件可选）面包屑 + 编辑区 + 状态栏；无侧栏、无面板。
- **工作区 IDE 态**：打开文件夹或执行全局搜索/构建时，平滑展开左侧虚拟化文件树与底部 输出/问题/搜索结果 面板；`F11` 随时回到专注外观。

> **渲染管线说明**：默认使用 Direct2D 软件光栅化（WARP）。实测在混合 GPU 笔记本上，硬件设备创建耗时 176–194 ms、额外占用 ~28 MB；软件光栅化仅 24.5 ms、~6.5 MB，且文本编辑场景仍保持 60fps 以上。需要 GPU 渲染时可设置环境变量 `NPIDE_D2D_MODE=hw`（或 `=default` 交由 Direct2D 自行选择）。

### 3.4 编码与换行

状态栏显示实际编码（UTF-8 / UTF-8 BOM / UTF-16 LE/BE / GB18030 / ANSI）与 EOL（CRLF/LF/CR）。保存严格保留原文件编码、BOM 与每行原有换行符，仅通过“以编码重新加载 / 转换保存”显式转换。写盘使用同目录临时文件 + `MoveFileExW` 原子替换，保留只读属性与 NTFS 权限。

### 3.5 工作区信任（Workspace Trust）

首次打开外部目录时进入**受限态**：允许编辑、高亮、本地诊断与面包屑；**不**自动执行构建任务、不加载工作区自定义脚本/配置、不启动工作区关联 LSP。顶部横幅点击“信任此文件夹”后进入完整模式，信任记录保存于配置目录，可按目录撤销。

### 3.6 编译器自动嗅探与 F7 直编

启动后后台并发探测主机工具链（约 1.5 s 内），状态栏胶囊显示默认工具链。首次使用时生成工具链环境快照并缓存；之后每次编译直接从缓存构造内存环境块（`PATH/INCLUDE/LIB` 等），**不再调用 `vcvars64.bat`**，单次 MSVC 拉起较传统方式节省 1.5 s 以上。F7 无需任何工程文件即可编译当前单文件，F5 编译并运行，输出面板中的错误行可直接点击跳转源码行列。

---

## 4 安全边界与隐私（摘要）

完整条款见 `03-工程任务安全边界说明.md`（`SEC-NPIDE-001`）。

- **洁净室红线**：不反编译/反汇编微软二进制，不复用其图标/位图/代码/本地化字符串。
- **系统零侵入**：`asInvoker` 标准用户；不替换系统 `notepad.exe`、不写 IFEO；不写 `HKCU\Environment` / `HKLM` 环境变量，不广播 `WM_SETTINGCHANGE("Environment")`。
- **零 Shell**：编译器/探针/LSP 一律 `CreateProcessW`（显式 `lpApplicationName` + 严格参数转义）并挂 Job Object，全树可秒杀；绝不 `cmd /c`、`powershell -Command`、`ShellExecute`。
- **工作区零信任**：未信任目录不执行任何工作区脚本/构建配置；上下文嗅探仅静态白名单读取。
- **编译器路径三级信任**：L1 官方/系统目录、L2 受控用户包管理器、L3（工作区/TEMP/Downloads/Desktop/UNC/可移动盘）**永不自动探测**，仅允许用户手动添加并经二次确认。
- **边界与熔断**：向上项目根探测 ≤ 5 层；NTFS Junction/Symlink 环路用文件唯一 ID 熔断；`> 20 MB` 文件、`> 100 KB` 单行、`> 256` 层 AST 嵌套自动降级保护。
- **隐私**：100% 离线，无任何遥测/自动更新/云端补全；日志默认脱敏（Token/密码/代理凭据），绝不记录源码正文。
- **进程树清理**：停止编译/关闭工作区时 `< 500 ms` 连根清剿 `cl.exe`/`link.exe`/`ninja.exe` 子进程树。

---

## 5 测试与验收

```text
tests/unit/        Catch2 单元测试（core/editor/intelligence/toolchain/security）
tests/security/    安全对抗矩阵 SV-01 ~ SV-14（伪造编译器、注入文件名、Junction 环路、环境零污染…）
tests/fuzz/        解析器/编码/大文件抗 DoS 压测（ASan 构建）
tests/bench/       启动/内存/100MB 大文件/高亮/补全/构建直注对比 vcvars 基准
tests/tables/      v1.3.0：17 门语法压缩解析表解压正确性与首次使用延迟（RAC-51）
tests/tables_concurrency/  v1.4.0：8 线程并发首载同一语法的竞态/对齐/单次解压断言（RAC-61）
```

```bash
ctest --test-dir build/debug -C Debug --output-on-failure   # 全量
ctest --test-dir build/asan  -C RelWithDebInfo -R fuzz      # ASan 压测
```

验收矩阵（`AC-01`~`AC-16`、`RAC-01`~`RAC-111`、`SV-01`~`SV-14`）实测结果记录于 `docs/ACCEPTANCE.md`。

---

## 5.1 v1.3.0 体积治理、折叠、可配置快捷键与 UI/UX 重构

- **零功能损失体积压缩（`SR-17`）**：17 门语法的解析表在构建期由专用 dumper 以 `sizeof` 字节级
  序列化、LZMS 压缩、回读校验后内嵌；运行期首次使用该语言时一次性解压进堆块（最慢 C# `8.6 ms`），
  并对每门语法断言“解析无 ERROR/MISSING + 根节点类型正确”。EXE `21,030 KB → 6,165.5/6,186.5 KB`。
- **真实折叠（`BR-60`）**：`DocumentAnalyzer` 对全部语种产出折叠区间；行号槽箭头、点击折叠、`⋯ N 行`
  摘要芯片、可见行映射与光标绕行全部落地。
- **可配置快捷键（`BR-59`）**：稳定命令 ID + `keybindings` 持久化 + ANSI-104 交互键盘图（筛选/录制/
  冲突/解绑/恢复默认），`Alt+F12`/`Alt+←`/`Alt+→` 等原硬编码热键纳入统一表。
- **字体真下拉（`BR-57`）**、**多标签溢出重构（`BR-58`）**、**词法/嗅探/引用/LSP 收口（`BR-61`–`66`、
  `SR-18`）** 详见 `docs/REMEDIATION-REPORT.md` §12。
- `tools/capture_v130_matrix.sh` 生成 30+ 张截图，对全部代码截图执行像素色彩断言，并强制校验
  字体下拉/全部标签下拉/快捷键映射弹层/折叠前后差异/设置 4 子页互异等交互证据。

## 5.1 v1.4.5 十四次审查修复要点

- **渲染裁剪（`UX-DROP-MICA-01`/`BR-111`）**：Mica/DirectComposition 与 `experimentalMica` 配置全链路
  移除，纯 `HwndRenderTarget` + 暗色标题栏/圆角；导入表 `d3d11/dcomp/dxgi` 归零，旧配置静默兼容。
- **安全（`LIVE-R14-01`/`SR-36`）**：`CanonicalExisting` 祖先回溯 + 物理路径拼接（fail-closed），
  `ResolveWorkspacePath` 返回真实物理路径，保存期逐级建目录并每级复核边界。
- **并发（`LIVE-R14-02`）**：`queueUiTask` 严格 UI 线程所有权 + 可合并低优通道，关键任务零丢弃。
- **交互/协议（`LIVE-R14-03/04/05`）**：末标签零抢焦点、单文件项目自动启桥、双档 `-32002` 预拒、
  冲突回滚新开标签、`Ctrl+Z` 提示单点拥有、PID 防溢出与会话令牌擦除。
- **减脂（`RULE-PERF-SIZE-01`/`RAC-106`）**：内嵌查询/语法 bundle 构建期 LZMS 压缩 + 懒解压，
  `.rdata -70.8 KB`，双 EXE 净缩 63.0/64.0 KB。

## 5.1 v1.4.4 十三次审查修复要点

- **数据/协议（`LIVE-R13-01/02/03`）**：列偏移翻倍与文末哨兵、自动打开/新建文件（含子目录）、`openTabs`
  对象数组/`activeTab:null`/`dirty buffer` 错误码。
- **内存与安全（`LIVE-R13-04/05/07/10/11`）**：`RunHostTask` 全值捕获+abandoned、`--acp-attach` 共享态、
  WorkspaceTrust/readOnly/confirmWrite 门禁、`FILE_FLAG_FIRST_PIPE_INSTANCE`+`D:P` DACL、令牌比对/擦除、
  manifest 身份校验。
- **后台与生命期（`LIVE-R13-06/08/09/12`）**：quiet 原语无弹窗不抢焦点、切目录/关文件夹/退出停桥、
  `file_size` 预检+超限保留 id+EOF `notifyChange`、队列不丢任务、8s 状态栏提示。

## 5.1 v1.4.3 十二次审查修复要点

- **安全/迁移（`AGENT-R12-01`、`BUILD-R12-01`）**：程序路径变更即清 Profile、Launch 双因子校验，env 不再
  跨程序泄漏；完整 MSVC 链接开关优先识别，`/IMPLIB`/`/INCREMENTAL`/`/DEFAULTLIB`/`/DYNAMICBASE`/`/debug`
  正确迁移。
- **核心（`LSP-R12-01`、`TOML-R12-01`）**：decoderMutex + 原子 initializeId；TOML 引号感知表头状态机。
- **UI（`AGENT-R12-02`、`UI-R12-01`）**：失败诊断去重、首击光标修正、QuickJump IME 起止消费与候选窗锚定。
- **新特性（`EXT-AGENT-01`）**：LiveAgentBridge 命名管道（owner-only + 256bit 令牌 + manifest + 单步
  Undo + expectedRevision）、`--acp-attach`、设置页 AI/ACP 开关与连接信息；默认关闭、零网络、不抢焦点。
- **治理（`CLEAN-R12-01`、`TRACKB-TERM-01`）**：dist 洁净、脚本零私人路径/版本单一来源、Track B 归档。

## 5.1a v1.4.2 十一次审查修复要点

- **ACP / Agent（`AGENT-R11-01/02`、`ACP-R11-01/02`）**：DirectWrite 折行测高、stderr/exitCode 诊断、
  `shared_ptr` TrustPolicy、受控 env、面板三列徽章/光标/熔断、maxSessionUpdates/agentInfo/initialize 门禁。
- **工具链管理器（`TOOLCHAIN-R11-01/02`）**：7 项 `▼` 真下拉（顶层/上翻/滚动/键盘/滚轮独占/外部点击仲裁）、
  空 toolchainId 语义、摘要 4 字段、代理对输入。
- **核心（`LSP-R11-01`、`BUILD-R11-01`、`TOML-R11-01`）**：LSP `ProcessGeneration` 代次、`/LIBPATH:` 迁移、
  `[[abc]`/JSON 二维数组 TOML 排误。
- **编辑器/弹窗（`EDIT-R11-01`、`UI-R11-01`）**：纯插入 Undo 折叠锚点、空槽 Snippet Tab、QuickJump 代理对
  与 IME 路由。
- **治理（`CLEAN-R11-01`）**：dist 洁净、无占位文档、脚本零私人路径、版本单一来源。

## 5.1b v1.4.1 十次审查修复要点

- **预设页（`PRESET-R10-01/02/03` / `BR-82/83/84`）**：下拉顶层绘制+自动上翻+滚轮、popup-first 点击
  仲裁、编辑缓冲与重命名可视化、设置页切换不回弹、F5 运行参数/工作目录/子系统透传、默认 Debug 无
  `_DEBUG`、`-L/-l//link/Oz` 迁移修正。
- **ACP（`ACP-R10-01/02/03` / `SR-24/25`）**：`AcpDiscovery` 零网络发现 + 内嵌模板 + Zed/`~/.acp`/PATH、
  共享 `.cmd→node.exe` 直启、L3 二次确认、UTF-8 路径、permission/terminal 完整接线、`--acp-server`
  信任门/快照/原子写/null id/超长帧。
- **Agent 面板（`AGENT-R10-01/02` / `BR-87/88`）**：快捷设置栏 + `AcpSettings` 持久化 + 无重叠布局 +
  主题令牌 + `hide()` 不断连 + 焦点隔离/剪贴板/中文 IME/代理对/DirectWrite 行高。
- **快速转跳（`UI-R10-02` / `BR-92`）**：双栏列宽预算/省略号裁剪/`:行号`/相对路径/滚轮/UTF-8 退格。
- **崩溃与生命周期（`TOML-R10-01`、`LSP-R10-01/02` / `SR-23`）**：TOML 越界止血、LspClient UAF、
  熔断持久化与工作区信任、`g_lastBlock` 原子化。
- **UI 尾项与治理（`UI-R10-01`、`CORE-R10-01`、`SBOM-R10-01`、`CLEAN-R10-01` / `BR-89/90/91`）**：
  快捷键热清除、Undo/Redo 折叠、注释内高亮、Snippet 幽灵槽、字体空锚点、SBOM 回归、体积与洁净。

## 5.1c v1.4.0 九次审查修复要点（历史）

- **折叠/滚屏（`CORE-R9-01` / `BR-70`）**：视觉行与文档行坐标系拆分，12 处绘制/布局路径只映射一次；
  折叠后滚屏不再白屏（截图 `v140-fold-collapsed-scrolled.png` 像素门禁），右移跨折/多行替换/空分析
  残留折叠全部修复。
- **TOML 1.0（`TOML-R9-01/02` / `BR-71/72`）**：查询与四处扫描器统一无转义字面量/三引号/任意位置 `#`/
  quoted key/inline table/ISO 日期/`inf`；`[table]`/`[[array]]` 可折叠、面包屑分层、无 C 语言误诊断。
- **LSP 端到端（`LSP-R9-01/02/03` / `SR-20/21`/`BR-73`）**：单消费者保序泵、`id:0`/字符串 id、
  rootUri/workspaceFolders 时序、Windows 工具根与 ACL 分级、环境白名单、4 GB Job 限制、servers.json
  内嵌回退、状态机可重连与 didSave、状态栏诊断面板。详见 `docs/LSP-VERIFICATION.md` §11。
- **结构化多编译预设（`BUILD-R9-01/02` / `BR-74/77`）**：17 字段预设 + 原子持久化/迁移、GCC `-l` 置后、
  参数指纹 A→B→A 必重编、运行实参/环境/工作目录/子系统、工具链对话框内增删改与字段化编辑。
- **ACP 双模（`ACP-R9-01` / `SR-22` / `BR-75`）**：`src/acp` 模块（NDJSON、零网络、零 Shell），
  `AcpClient`（受信 Agent、未保存缓冲、写权限审批+单步撤销）与 `--acp-server` 无头模式（诊断/符号/
  受信构建、越权 `-32001`）、AgentPanel 对话停靠面板与权限 diff 卡。
- **UI/交付**：快捷键 0 键帽与 QuickFix 触发源、TabBar 越界/分窗/滚动钳位、字体记忆与弹层位置、
  主题 alpha 保底；SBOM 无 CRLF 撕裂、`dist/**` 零 `userdata/`、`npide_bench` 宿主自适应门禁。

## 5.2 v1.2.0 多语言与引用感知能力（沿用）

- **17+ 语言真实语法高亮**：9 门 MIT Tree-sitter（Python/Go/C#/Bash/Rust/JavaScript/TypeScript/YAML/TOML）
  与 22 套声明式 `resources/syntaxes/*.syntax.json` 规则（Shell/SQL/HTML/XML/CSS/Java/INI/Makefile/
  Dockerfile 等），全部语言在无 LSP 时也有彩色高亮；声明式规则支持跨行注释/字符串/heredoc/插值，
  portable 包可在 `syntaxes/` 目录自定义扩展，standalone 内嵌零外部依赖。
- **编辑区引用感知**：光标同名符号读写高亮（读/写不同底框 + 滚动条刻度）、双源悬停符号卡（LSP 优先，
  回退本地工程索引）、参数签名卡、行末 `N refs` CodeLens、Alt+F12 Peek 预览、Ctrl+Hover 下划线 +
  Ctrl+Click 跳转；Shift+F12 跨工程引用、`.`/`->`/`::` 成员补全、F12 消歧与 Alt+←/→ 导航历史。
- **LSP 扩展**：Python/Go/C#/JS/TS/Shell 服务自动探测（pyright|pylsp、gopls、csharp-ls、tsserver、
  bash-language-server），`resources/lsp/servers.json` 可扩展；冷启动 didOpen 竞态、语义令牌叠色与
  开关实时生效已修复。
- 上述能力的像素级验收由 `tools/capture_v140_matrix.sh` + `tools/check_highlight_colors.py` 强制执行
  （全灰截图 0 个同色 run，必定 FAIL），杜绝“文件大小通过、实际全灰”的假验收。

## 6 已知限制（v1.3.0）

- P2 能力（多光标、Minimap、i18n 词表）不在 v1.0 范围内，见需求单第 11 节与 `W8`。
- **解析表懒解压的内存行为**：每种语言首次打开时把其解析表解压进一个堆块（最大 C# 约 7 MB）并常驻，
  **未使用的语言不占内存**——空载私有内存实测 30.3 MB（v1.2.0 为 31.5–34.5 MB），同时打开多种重型
  语言时进程内存随语言数增加。详见 `docs/ARCHITECTURE.md` §14.1。
- **渲染与内存**：产品使用 **不透明 HWND 渲染**（Release 实测启动 67–71 ms、空闲修剪后工作集 16–17 MB、
  私有内存 29–31 MB），并实现「首帧后空闲工作集修剪 + 按需懒加载」以满足 `NFR-01`（启动 < 150 ms、
  空载工作集 < 30 MB）。v1.4.5 已彻底舍弃实验性半透明 Mica / DirectComposition 渲染栈：不再链接
  `d3d11.lib`/`dxgi.lib`/`dcomp.lib`，`NPIDE_RENDERER` 环境变量不再切换渲染后端，窗口仅保留暗色标题栏
  （`DWMWA_USE_IMMERSIVE_DARK_MODE`）与 Win11 圆角（`DWMWA_WINDOW_CORNER_PREFERENCE`）。详见
  `docs/ACCEPTANCE.md`。
- **LSP**：采用“自动发现主机已装服务器”策略（`Q-03`），不捆绑任何 LSP 二进制；未安装 `clangd` /
  `lua-language-server` 时自动降级为纯本地 Tree-sitter 能力。v1.0.1 已用官方 `lua-language-server 3.19.2`
  完成真实端到端联调（Ready/诊断/补全/进程清理），该二进制仅用于测试，不随产品分发。
- **多屏 HiDPI**：本机为单屏 125% 缩放；100%/125%/150%/200% 布局与弹窗坐标已通过强制 DPI 验证工具与截图逐项核查，
  真实多显示器跨屏拖动 `WM_DPICHANGED` 与最小化修剪的物理行为建议在宿主多屏环境做一次人工走查。
- **交互走查**：标签拖拽拆窗、“关闭其他标签页”确认流、右键菜单/面包屑弹窗坐标等已完成代码级与启动级验证，
  建议按其对应的 `RAC-06`~`RAC-08` 做一次人工 GUI 走查。
- 发布二进制未做 Authenticode 数字签名（见 `RSK-09`：可本地复现构建或自行签名；不提供伪造签名）。
- 首帧 40 ms 解析门禁对宿主机负载敏感，发布/CI 门禁建议在无并行编译的安静环境执行（详见 `docs/ACCEPTANCE.md`）。
- 代码调试器、插件市场、云端同步按需求单“明确不做”范围不提供。
- 非 Tree-sitter 语言的折叠/大纲/引用为启发式词法兜底（多行签名、宏内声明可能漏识别）；
  Python/Go/C#/JS/TS/Lua 的真实语义能力依赖宿主是否安装对应 LSP server（不随产品分发）。
- **LSP 服务端形态**：本机未安装 pyright/pylsp/gopls/csharp-ls 等真实服务端，v1.3.0 的探测顺序、
  `args` 保真、握手时序与语义令牌能力由 mock + 单测覆盖，**未做真实会话联调**；npm 安装的
  `*.cmd` shim 通过解析其 node 入口以 `node.exe` 直接拉起（不经 `cmd.exe`，遵守 RED-05），
  解析失败时给出可诊断提示而不降级到不安全路径。
- **快捷键热重载**：`config.json` 中 `keybindings` 在启动与快捷键对话框保存后生效；
  运行中手工编辑 config.json 后需重启（或重新打开对话框保存）才能应用。
