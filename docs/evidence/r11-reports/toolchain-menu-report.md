# v1.4.2 十一次审查整改 — toolchain-menu 工作包报告（T1.1 / T1.2 / T2.4 / T3.1-ToolchainDialog）

| 项 | 内容 |
|---|---|
| 工作包 | `toolchain-menu`（共享任务 `task-53`） |
| 基线 | `D:\DSh workspace\NotePad-LiteIDE` HEAD=`3314903`（v1.4.1，起工工作树干净） |
| 依据 | 43 §0.3/§2.1/§2.2/§2.3、44 §2.1/§2.2、45 `T1.1`/`T1.2`/`T2.4`/`T3.1`（对话框部分）、46 `BR-96`/`BR-97`/`BR-99`、`RAC-87`/`RAC-89` |
| 缺陷编号 | `TOOLCHAIN-R11-01`（P0）、`TOOLCHAIN-R11-02`（P1）、`TOML-R11-01`（P2）、`UI-R11-01`（P2，ToolchainDialog 部分） |
| 写作用域 | `src/ui/ToolchainDialog.{hpp,cpp}`、`src/ui/SettingsTab.{hpp,cpp}`、`src/core/LanguageId.cpp`、`tests/ui/ui_build_preset_management_test.cpp`、`tests/unit/core_language_r9_test.cpp`（+ `_logs/r11/`） |
| 构建目录 | `build/toolchainmenu`（Debug，`--parallel 2`，一次一个 target） |

---

## 1. 缺陷实证（先核实，后修改）

以下行号均为 **v1.4.1 `3314903` 原始基线**行号（`git show HEAD:<file>` 核对）。

### 1.1 `TOOLCHAIN-R11-01`（P0）7 个 `▼` 控件 `TOOLCHAIN-R11-01`：真实存在

- `src/ui/ToolchainDialog.cpp#L1514-L1560`（`drawPresetForm`）：对 6 个枚举字段与 `ToolchainId` 统一 `isEnum` 绘制 `value + "  ▼"`（L1558-L1559），视觉上就是下拉框。
- `src/ui/ToolchainDialog.cpp#L1753-L1770`（`clickPresetForm`）：点击 `ToolchainId` 仅 `cycleToolchainField(1)`、其余 6 项仅 `cyclePresetField(field, 1)` —— **零弹出菜单，只有单向盲循环**。
- `src/ui/ToolchainDialog.cpp#L2236-L2255`（`WM_KEYDOWN` 的 Tab 提交分支）：`while (next < Count) { if (!IsEnumPresetField(candidate) && candidate != ToolchainId) break; ++next; }` 显式跳过枚举与 `ToolchainId`，键盘不可达。
- 结论与报告单一致；另发现 `WM_KEYDOWN` 在 `presetMenuOpen_` 时对未识别键会穿透到卡片列表导航（顺手收敛为“菜单打开吞掉全部按键”）。

### 1.2 `TOOLCHAIN-R11-02`（P1）：真实存在

- `src/ui/ToolchainDialog.cpp#L1537-L1560`：`value = toolchainDisplayName(stored)` 得到“跟随活动工具链”，随即 `placeholder = stored.empty()`，最后 `shown = placeholder ? "（未设置）" : (isEnum ? value + "  ▼" : value)` —— 空 `toolchainId` 被覆盖成“（未设置）”且丢箭头。
- `src/ui/ToolchainDialog.cpp#L2122-L2150`（`WM_MOUSEWHEEL`）：仅当指针落在 `presetMenuRect_` 内才滚菜单，否则**继续滚底层表单/卡片**（菜单打开时滚轮穿透）。
- `src/ui/SettingsTab.cpp#L786-L811`（`drawToolchain` 摘要）：只输出 `C/C++ 标准/优化/警告/调试符号/宏/头目录/库目录/链接库/输出/运行参数/环境/子系统`，**漏 `toolchainId`、`extraCompileFlags`、`extraLinkFlags`、`runWorkingDir`** 四项。

### 1.3 `TOML-R11-01`（P2）：真实存在

- `src/core/LanguageId.cpp#L518-L546`：`arrayTable` 只检查 `line[1]=='['` 后按 `open=2, close=size-2` 截体，**未校验 `line[size-2]==']'`**，故 `[[abc]` 被截成裸键 `ab` 而放行；`[["a", "b"]]` 的体 `"a", "b"` 首尾都是引号，被当作“quoted key”放行。
- `src/core/LanguageId.cpp#L617`：`PrefixLooksLikeToml` 只要 `sawSection && (sawTomlValue||sawKnownTable||sawArrayTable)` 即判 `Toml`，因此上述两者都会得到 `LanguageId::Toml`。

### 1.4 `UI-R11-01`（P2，ToolchainDialog 部分）：真实存在

- `src/ui/ToolchainDialog.cpp#L2294-L2304`（`WM_CHAR`）：`AppendUtf8(utf8, static_cast<char32_t>(character))` 直接把单个 `wchar_t` 当标量。而 Win32 对代理对字符分两条 `WM_CHAR` 投递，`EncodingDetail.hpp#L64-L67` 会把孤立高/低代理替换为 `U+FFFD` → emoji/CJK 扩展 B 被拆成两个 `�`。
- 同仓 `AgentPanel.cpp#L363-L376`（`AgentTextField::AppendUtf16Unit`）已有正确语义：高代理缓存、低代理拼接、孤立低代理丢弃；本工作包按同一语义补齐 `ToolchainDialog`。

---

## 2. 实现内容

### 2.1 T1.1（P0）7 个 `▼` 控件真下拉 + Tab 键盘

`src/ui/ToolchainDialog.{hpp,cpp}`：

- **纯模型/纯几何（可单测）**：
  - `static bool IsSelectPresetField(PresetField)`（6 枚举 + `ToolchainId`）；
  - `static FieldMenuModel BuildEnumFieldMenuOptions(field, current)`、`BuildToolchainFieldMenuOptions(ids, labels, current)`（首项=“跟随活动工具链”，快照里已消失的 `toolchainId` 仍保留可选，`current` 为 ✓ 索引）；
  - `static RectF FieldMenuRect(anchor, optionCount, clientWidth, clientHeight)`：默认锚在 `valueRect` 下方，空间不足自动**上翻**，水平/垂直钳位；`FieldMenuRows` / `FieldMenuMaxScroll` 负责 >8 项滚动。
- **状态**：`fieldMenuOpen_/fieldMenuField_/fieldMenuRect_/fieldMenuRows_/fieldMenuValues_/fieldMenuLabels_/fieldMenuCurrent_/fieldMenuCursor_/fieldMenuScroll_/hoverFieldMenu_`。
- **绘制**：`drawFieldMenuOverlay()` 在 `paint()` 的**最末**（`drawPresetMenuOverlay` 之后）绘制：投影 + 圆角 + focusRing 边框、当前项 `✓`、hover/键盘游标高亮、>8 项细滚动条；`layoutControlsForSize()` 每次重排都会 `layoutFieldMenu()` 重新锚定（窗口缩放/DPI/表单滚动均不脱锚）。
- **鼠标**：`clickPresetForm` 命中 7 个 `▼` 单元格改为 `focusPresetField + openFieldMenu`（不再盲循环）；`clickFieldMenu` 做 popup-first 仲裁——选项选中即写回，菜单 chrome 消费，点外部/再次点锚点只关闭并**消费**，绝不落到下层控件；`updateHoverState` 在字段菜单打开时清除 `hoverButton_/hoverCard_/hoverField_/hoverPresetButton_/hoverPresetCombo_/hoverPresetMenu_`，只保留 `hoverFieldMenu_`。
- **键盘**（`handleFormNavigationKey`，WM_KEYDOWN 与测试 seam 共用同一实现）：
  - `Tab` 焦点遍历不再跳过枚举/`ToolchainId`：从卡片区按 `Tab` 进入表单第一个单元格（C 标准），逐格前进；文本编辑态 `Tab` 先提交再前进到 `previousField+1`（含枚举/工具链），前进基于提交前字段，不会回跳；
  - 选中 `▼` 单元格（非文本编辑）时 `Space`/`Enter`/`Alt+Down` 展开、`Up`/`Down` 游走表单、`Esc` 收起菜单→再 `Esc` 仅离开单元格、第三次才关窗；
  - 菜单打开时 `Up/Down/Home/End` 移动游标、`Enter/Space` 选中、`Tab` 收起并前进、`Esc` 收起；其余按键一律吞掉。
- **写回宿主**：选中即 `setActivePresetField()`（走既有 `onBuildPresetsChanged` 通知/持久化契约），并写 `statusMessage_`。

### 2.2 T1.2（P1）空 ToolchainId 展示、滚轮独占、SettingsTab 摘要

- `presetFieldShownText()` 成为表单显示文本唯一来源：`ToolchainId` 恒为 `<displayName> + "  ▼"`，空值即 `"跟随活动工具链  ▼"`（灰色提示色但保留箭头）；文本字段空值仍 `（未设置）`（无箭头）。
- `handleMouseWheel()` 单一仲裁：**字段菜单打开**→仅指针在菜单内滚菜单，全部消费；**主预设菜单打开**→同理；两者都关才允许滚表单/卡片。
- `SettingsTab::BuildPresetSummaryLines()` 纯函数成为摘要唯一来源（绘制与测试共用），补齐：`工具链`（空→跟随活动工具链）、`额外编译参数`、`额外链接参数`、`运行工作目录`（空→可执行文件目录）；`presetSummaryTextForTest()` 暴露 headless 断言入口。

### 2.3 T3.1（P2）ToolchainDialog 的 UTF-16 代理对输入（与 AgentPanel 同语义）

- 新增 `pendingHighSurrogate_` 与 `handleEditCharacter(wchar_t)`：高代理缓存不插入；低代理在缓存存在时拼成一对 → `Utf16ToUtf8` 一次插入；孤立低代理丢弃；普通字符清空缓存后插入。`WM_CHAR` 与 `typeEditCharacterForTest`/`handleEditCharacterForTest` 走同一函数。
- 清理点：`focusPresetField` / `commitActiveEdit` / `cancelActiveEdit` / `WM_IME_STARTCOMPOSITION` / `GCS_RESULTSTR` / `WM_IME_ENDCOMPOSITION`。
- IME 沿用既有 `inputRect_` 锚点（重命名 10 DIP 内缩、字段 `labelWidth+8`）与 `composition_` 绘制；IME 结果串本就走 `Utf16ToUtf8(wstring)`（整对），补齐双代理缓冲后与 `AgentPanel::AgentTextField::AppendUtf16Unit` 语义一致。

### 2.4 T2.4（P2）`LooksLikeTomlTableHeader()` 收紧

`src/core/LanguageId.cpp`：
- `arrayTable` 必须镜像收尾：`line[line.size()-2] == ']'`，否则 `return false`（`[[abc]` 被拒）；
- `arrayTable` 的 body 含 `,` 直接拒绝（`[["a", "b"]]` / `[["a","b"]]` 这类 JSON 二维字符串数组不再误判）；
- 合法 `[[table]]` / `[[tool.poetry]]` / `[package]` 行为不变。

### 2.5 追加：截图证据 API（lead 要求，RAC-87 截图矩阵）

`ToolchainDialog` public：
- `void openFieldMenuForCapture();`（默认打开「优化等级」Optimization）；
- `void openFieldMenuForCapture(int fieldIndex);`（传 `PresetField` 枚举值）。

复用真实 `openFieldMenu`（同一选项模型/锚定/翻转/滚动），光标置当前 `✓` 项并 `layout+Invalidate`，供 `--open-toolchain-field-menu` 在 `show()` 之后调用。与主预设菜单互斥（打开字段菜单自动收起预设菜单），已编译进 `npide_ui.lib`。

---

## 3. 测试与结果（真实执行）

### 3.1 新增/扩展用例

`tests/unit/core_language_r9_test.cpp#L141` 新增
`array-of-table headers need symmetric ]] and JSON arrays are not TOML (BR-99)`：
合法 `[[features]]`/`[[dependencies]]`/`[[tool.poetry]]`/`[package]+[[dependencies]]` 仍 `Toml`；`[[abc]`、`[[abc]` 带 `key="x"` 断言 `!= Toml`；`[["a", "b"]]`/`[["a","b"]]` 断言 `PlainText`。

`tests/ui/ui_build_preset_management_test.cpp` 新增 8 个 `[v142]` 用例（L880-L1244）：

| 用例 | 覆盖 |
|---|---|
| `field dropdown model and placement are pure and cover the 7 cells` | 7 个 `▼` 字段识别、选项模型/`✓` 索引/未插拔工具链保留、下开/上翻/横向钳位/8 行高度上限/`FieldMenuRows` |
| `clicking each of the 7 ▼ cells opens a menu and selecting writes the field` | 逐字段真实点击（`handleClick` 仲裁）打开、锚定 `valueRect`、当前项 ✓、选中行写回 preset 并触发宿主 `onBuildPresetsChanged` |
| `field dropdown flips up, scrolls >8 toolchains and owns the mouse wheel` | 10 工具链→11 选项、最后一行自动上翻、菜单内滚轮只滚菜单、菜单外滚轮吞掉不动表单、滚到底选中第 10 个工具链、关菜单后同点恢复滚表单 |
| `Tab reaches every ▼ cell and Space/Enter/Esc drive the field menu` | Tab 入表单/逐格遍历含枚举、Space 展开、Down 游标、Enter 选中、Esc 两级收起、文本编辑 Tab 提交后能走到 ToolchainId |
| `field dropdown masks underlying hovers and consumes outside clicks` | 菜单打开清空全部底层 hover；外部点击只关闭且不启动编辑；二次点锚点只关闭 |
| `empty ToolchainId keeps the follow-active hint and the ▼ arrow` | `"跟随活动工具链  ▼"`、探测后显示名+箭头、文本字段 `（未设置）` 无箭头 |
| `ToolchainDialog field editor joins UTF-16 surrogate pairs (T3.1)` | emoji U+1F600、CJK 扩展 B U+20000 不拆半；高代理+普通字符不污染；孤立低代理丢弃；提交写回与重命名缓冲一致 |
| `SettingsTab preset summary shows toolchain, extra flags and run workdir` | 摘要含 4 个补齐字段及值；空值回退“跟随活动工具链/（无）/可执行文件目录” |

### 3.2 构建与 ctest（Debug / build/toolchainmenu）

构建命令（全程 `--parallel 2`、一次一个 target）：
```bash
cmake --build build/toolchainmenu --config Debug --parallel 2 --target npide_test_core
cmake --build build/toolchainmenu --config Debug --parallel 2 --target npide_test_ui
```

最终合并门禁（真实执行，2026-11-26 19:34 左右，build/toolchainmenu）：
```bash
ctest --test-dir build/toolchainmenu -C Debug -R "npide_test_ui|npide_test_core" --output-on-failure
```
```text
Test project D:/DSh workspace/NotePad-LiteIDE/build/toolchainmenu
    Start 1: npide_test_core
1/2 Test #1: npide_test_core ..................   Passed   14.87 sec
    Start 8: npide_test_ui
2/2 Test #8: npide_test_ui ....................   Passed    7.09 sec

100% tests passed, 0 tests failed out of 2

Total Test time (real) =  21.97 sec
```

补充单测聚焦执行：
- `npide_test_core.exe "[toml]"` → `All tests passed (40 assertions in 3 test cases)`（含本包新增 BR-99 用例）；
- `npide_test_ui.exe "[fieldmenu],[unicode],[summary]"` → `All tests passed (239 assertions in 8 test cases)`（本包新增全部用例）。

> 过程说明：构建期间共享工作树中其他工作包的 `src/core/Settings.cpp`、`src/ui/AgentPanel.cpp` 等存在中间态，首轮构建曾失败（非本包文件）；等对应 owner 提交后本包重建通过。首轮 `npide_test_core` 唯一失败（`core_build_preset_test.cpp(423)` `/LIBPATH:"D:\a b"`）经 core-editor 确认是其测试输入未加引号、随后由其修复；重建后上述合并 ctest 100% 通过。


---

## 4. 写域合规

- 仅修改：`src/ui/ToolchainDialog.hpp|cpp`、`src/ui/SettingsTab.hpp|cpp`、`src/core/LanguageId.cpp`、`tests/ui/ui_build_preset_management_test.cpp`、`tests/unit/core_language_r9_test.cpp`，以及本报告 `_logs/r11/toolchain-menu-report.md`。
- 未触碰：`MainWindow.*`、`QuickJumpPopup`、`EditorViewport/TextDocument`、`LspClient`、`Settings.cpp/Acp/**`、CMake/`tests/CMakeLists.txt`、版本号。
- 未 `git commit/checkout/reset`；未运行 GUI（截图由 lead 的 `--open-toolchain-field-menu` 矩阵负责）。
- 与其它工作包的可见边界：`settings.cpp` 的 `/LIBPATH` 迁移（T2.2）与 `AgentPanel`/`AcpClient`（T0.x）由其他 owner 负责，本包只在共享工作树中被动编译到它们；`npide_test_core` 若出现其归属失败会标注。
