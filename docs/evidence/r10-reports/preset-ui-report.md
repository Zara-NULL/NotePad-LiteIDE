# preset-ui 工作包报告（T1.1 / T1.2 / T1.3 + T4.1 尾项）

- 仓库：`D:\DSh workspace\NotePad-LiteIDE`，基线 `git HEAD=0d79423`（v1.4.0），未 commit / 未改版本号
- 共享任务：`task-45`（已 claim，完成时置 completed）
- 构建/测试目录：仅 `build/preset`（Debug，VS2026 x64，`NPIDE_BUILD_TESTS=ON`, `NPIDE_GRAMMAR_P1=ON`, `NPIDE_GRAMMAR_COMPRESS=ON`）
- 依据：`39 §0.1 / §2.1 PRESET-R10-01/02 / §2.2 PRESET-R10-03`、`40 §1.1`、`41 T1.1–T1.3`、`42 BR-82/83/84、RAC-72/73`
- 写作用域：`src/ui/ToolchainDialog.{hpp,cpp}`、`src/ui/SettingsTab.{hpp,cpp}`、`src/toolchain/CompilerFlagPolicy.{hpp,cpp}`、`src/ui/MainWindowCommands.cpp`（仅构建/运行函数+匿名 helper）、`tests/ui/ui_build_preset_management_test.cpp`、`tests/unit/core_build_preset_test.cpp`、`tests/unit/toolchain_build_preset_test.cpp`。未触碰 `core/Settings.*`、`MainWindow.hpp/.cpp`、`MainWindowAcpWiring.cpp`、CMake。

## 0. 结论一览

| 需求 | 结果 | 代码落点 | 测试 |
|---|---|---|---|
| PRESET-R10-01 / BR-82 / RAC-72：下拉顶层绘制、自动上翻、>8 滚动、点击/键盘/Esc 仲裁、无穿透无双悬停 | ✅ | `ToolchainDialog::drawPresetMenuOverlay`(cpp#L1411) 在 `paint()` 末尾 endDraw 前绘制；`layoutControlsForSize`(#L879) 上翻+滚动；`clickPresetBar`(#L1680)/`clickPresetForm`(#L1753)/`updateHoverState`(#L1957)/`handlePresetMenuKey`(WM_MOUSEWHEEL/KEYDOWN) | `ui_build_preset_management_test.cpp` 10 个 `v141` 用例，含 2 项上翻 / 10 项滚动选中第 9、10 项 / 二次点击只关闭 / 外部点击被消费 / hover 遮罩 |
| PRESET-R10-02 / BR-83：逐键不覆写、重命名可见、表单裁剪滚动、Ctrl+C/V/X、Delete 全清、IME 锚点、设置页不回弹、取消 4 胶囊上限 | ✅ | `commitActiveEdit`(#L691)/`cancelActiveEdit`(#L726)/`insertEditText`(#L740)/`handleClipboardShortcut`(#L771)/`drawPresetComboText`(#L1326)/`drawPresetForm`(#L1500)；`SettingsTab::switchActivePreset`(SettingsTab.cpp#L184 删除 rebound)、胶囊自动折行(#L745) | 连续输入 11 个文本/列表字段（285 断言）、重命名原子提交、UTF-16 剪贴板、8 胶囊折行且 `onBuildPresetChanged==0` |
| T4.1 / UI-R10-01 尾项：`fontDropdownRect_` 空锚点禁止弹菜单 | ✅ | `SettingsTab::onMouseDown` `if (fontDropdownRect_.empty()) return true;`（SettingsTab.cpp#L907） | `SettingsTab never opens the font dropdown against an empty anchor`；另有“滚到边缘扫描 + 每帧 hit⇒非空锚点”不变量 |
| PRESET-R10-03 / BR-84 / RAC-73：F5/Ctrl+F5 尊重 preset.toolchainId 并透传 runArguments/runEnvVars/runWorkingDir/subsystem；默认 Debug 无 `_DEBUG`；`-L`/`-l`//`/link`/引号转义/Oz | ✅（`_DEBUG`、`-L`/`-l`//`/link`/转义由 lead 在 core/Settings 修，我补齐 `Oz→/O1` 与主窗口链路） | `CompilerFlagPolicy.cpp#L267`（Oz→/O1）；`MainWindowCommands.cpp`：`RunExecutableWithActivePreset`(#L98)、`RunLastBuild`(#L628)、build finished 运行(#L1928)、`startBuild` 删除 toolchainId 覆盖(#L1795)、Debug/Release 预设命令同步 toolchainId(#L649)；`ToolchainDialog` 新增 `PresetField::ToolchainId` 选择行（cpp#L1500 表单/`cycleToolchainField`） | toolchain 测试：Oz 映射、`-L` 在 `-l` 前、`/link` 恰好一次、Debug 无 `_DEBUG`、`makePresetTarget` 全字段透传；core 测试：`-L`/`-l` 迁移分类、引号+反斜杠往返、默认 Debug 无 `_DEBUG` |

## 1. 缺陷核实（先核实 v1.4.0 基线，全部属实）

用 `git show HEAD:src/...` 对 `0d79423`（v1.4.0）逐条核对，与 `39` 报告描述一致：

### 1.1 PRESET-R10-01（`39 §0.1-1..3 / §2.1`）
1. **Z-Order 倒置属实**：`HEAD:src/ui/ToolchainDialog.cpp` `paint()` 中 `drawPresetBar(ctx)`（HEAD#L1015）内部绘制 `presetMenuRect_`（HEAD#L1106-L1128），随后才绘制表单（HEAD#L1016）与 Region-3 动作按钮（HEAD#L1018-L1064）→ Direct2D 按提交顺序覆盖，底部按钮压在弹层上。
2. **固定向下展开 + 8 项截断属实**：`layoutControls()` HEAD#L708-L719：`presetMenuRect_ = FromXYWH(presetComboRect_.left, presetComboRect_.bottom + 2.0f, 240, visibleCount*24+6)`，`visibleCount = std::min(presets_.size(), 8)`；无滚轮、无滚动条 → 560 DIP 客户区时 `top=height-58`，2 项菜单高 54 直接骑在动作栏上，3 项以上溢出客户区底边；第 9 项起不可选。
3. **二次点击自锁/点外穿透/双悬停/Esc 误关窗属实**：`clickPresetBar()` HEAD#L1255-L1272：菜单开启时先 `presetMenuOpen_=false`（HEAD#L1264），随后 `if (presetComboRect_.contains(point)) { presetMenuOpen_ = !presetMenuOpen_; }`（HEAD#L1267-L1268）又翻回 true；点外部仅置 false 不消费点击；`WM_MOUSEMOVE` HEAD#L1433-L1483 无菜单遮罩；`WM_KEYDOWN VK_ESCAPE` HEAD#L1508-L1512 直接 `close()`。

### 1.2 PRESET-R10-02（`39 §0.1-4 / §2.1`）
1. **每键覆写属实**：`setActivePresetField()` HEAD#L496-L522 末尾 `syncLegacyFlagsFromActivePreset()`（HEAD#L519/L565-L571）把 `customFlags_=JoinFlagText(active->extraCompileFlags)`、`flagsCaret_=size`；`WM_CHAR/VK_BACK/VK_DELETE/WM_IME_COMPOSITION → notifyFlagsChanged → applyEditBufferToField → setActivePresetField`，非 ExtraCompileFlags 字段第 2 键即被清空，ExtraCompileFlags 吃末尾空格/开引号。
2. **重命名盲打属实**：`drawPresetBar()` HEAD#L1072-L1085 在 `focusField_ == kFocusRename` 时仍绘制 `"预设: " + active->name + "  ▼"`；表单无 `pushClip`/滚动条；无 Ctrl+C/V/X；`VK_DELETE` HEAD#L1528 无视 `flagsSelectAll_`；`WM_IME_STARTCOMPOSITION` HEAD#L1636 锚点 `inputRect_.left + 10`（字段态应为 +label+8）。
3. **SettingsTab 切预设回弹属实**：`SettingsTab::switchActivePreset()` HEAD#L184-L194 在 `onActivePresetChanged(presetId)` 之后紧接着 `onBuildPresetChanged(buildDebugPreset_)`（HEAD#L192）→ `MainWindow.cpp#L385-L390` 执行 `Command::BuildDebugPreset/BuildReleasePreset` → 活动预设被改回内置 `debug/release`；另 `maxPills = 4`（HEAD#L744）硬截断。

### 1.3 PRESET-R10-03（`39 §2.2`）
1. **运行参数未接线属实**：`HEAD:src/ui/MainWindowCommands.cpp#L587-L601` 的 `RunLastBuild` 调无参 `runExecutable()`；`#L1741-L1754` 的 `startBuild` 强制 `target.toolchainId = activeToolchainId_` 覆盖 `makePresetTarget()` 带上的 `preset.toolchainId`；build finished（`#L1867-L1885`）同样无参 `runExecutable()` → `runArguments/runEnvVars/runWorkingDir/subsystem` 全部失效。
2. **默认 Debug `_DEBUG` / 迁移 bug 属实**：`HEAD:src/core/Settings.cpp#L613` `MakeDefaultDebug()` 含 `_DEBUG`（静态 /MT 下 LNK2001）；`AppendLegacyFlag()` `#L337-L348` 把 `-L` 并入 `libraries`、`/link` 入 `extraLinkFlags`；`SplitFlagText()` 不反转义 `JoinFlagText()` 的引号转义；`CompilerFlagPolicy.cpp#L265` `Oz` MSVC→`/O2`。**其中 core/Settings.* 为 lead 所有，lead 已修（`_DEBUG`、`-L/-l`、`/link`、引号转义），本包只修 `Oz→/O1` 与主窗口链路。**
3. **`toolchainId` 无 UI 选择行属实**：v1.4.0 `PresetField` 枚举 17 项，无 toolchain 字段，`BuildPreset::toolchainId` 只能手改 config.json。

### 1.4 T4.1 / UI-R10-01 尾项
`SettingsTab::paint()` 用 `clipped.empty()?RectF{}:clipped` 写入 `fontDropdownRect_`，但 `onMouseDown()` 在 `ActionFontDropdown` 命中时不检查空锚点就直接 `delegate_.onRequestFontDropdown(fontDropdownRect_, ...)` → 行在视口边缘只露 1–7 DIP 时 `clipped` 为空的坐标会以 `(0,0)` 弹菜单（`39 §0.5 LSP-R9-03/UI-R9-03 复核` 记载）。

## 2. 改动清单（工作树行号）

### 2.1 `src/ui/ToolchainDialog.hpp`（+86 行）
- `PresetField` 增加 `ToolchainId`（`Count` 17→18，仍 9 行两列）。
- 新增 public 截图/测试接缝：`layoutForTest`、`setPresetMenuOpenForTest`、`presetMenuRectForTest/RowsForTest/ScrollForTest`、`scrollPresetMenuForTest`、`clickPresetBarForTest`、`focusPresetFieldForTest`、`typeEditCharacterForTest`、`commitEditForTest`、`cancelEditForTest`、`beginPresetRenameForTest`、`presetComboTextForTest`、`updateHoverForTest`、`hover*ForTest`、`clipboardActionForTest`、`presetMenuKeyForTest`、**`openPresetMenuForCapture()`**（lead 截图钩子用，已 send_message 确认 ready）。
- 私有新增 `layoutControlsForSize`、`drawPresetMenuOverlay`、`drawPresetComboText`、`commitActiveEdit`、`cancelActiveEdit`、`insertEditText`、`handleClipboardShortcut`、`notifyLiveEditChanged`、`updateHoverState`、`clampPresetMenuScroll`、`ensurePresetMenuCursorVisible`、`scrollPresetMenu`、`handlePresetMenuKey`、`beginPresetRename`、`toolchainChoiceIds`、`toolchainDisplayName`、`cycleToolchainField`、`presetComboDisplayText`、`refreshTestLayout`；`notifyPresetsChanged(bool throttle=false)`。
- 新成员：`presetMenuScroll_`、`presetMenuCursor_`、`formScroll_`、`formContentHeight_`、`formTrack_`、`editOriginal_`、`lastPresetNotify_`、`testLayoutWidth_/Height_`。

### 2.2 `src/ui/ToolchainDialog.cpp`（+1035/-207）
- **T1.1**：
  - `layoutControls()` 拆为 `layoutControlsForSize(width,height)`（#L879）：弹层空间不足自动上翻 `top = std::max(kPadding, presetComboRect_.top - 2.0f - menuHeight)`（else `combo.bottom+2`）；所有预设行按 `index*24 - presetMenuScroll_` 生成（`presetMenuRows_.size()==presets_.size()`），`>8` 时滚动范围 `contentHeight-menuHeight`；`>8` 时 `presetMenuScroll_` 钳位。
  - `paint()` 在 `endDraw()` 之前最后一步 `drawPresetMenuOverlay(ctx)`（#L1411），含 `theme.popupShadow` 4 DIP 半透明投影 + 焦点色边框 + `pushClip` 行绘制 + 右侧 3 DIP 细滚动条。
  - `clickPresetBar()`（#L1680）：菜单开启时**Popup-First**——命中菜单行=选中关闭；命中 combo=只关闭并 `return true`（不再翻回）；点外部=关闭并 `return true`（不穿透）；菜单关闭时命中 combo=提交编辑→打开→光标定位 active→`ensurePresetMenuCursorVisible`。
  - `WM_MOUSEMOVE`→`updateHoverState()`（#L1957）：菜单开启时清空 `hoverButton_/hoverField_/hoverCard_/hoverPresetButton_/hoverPresetCombo_/hoverInput_`，只保留菜单行 hover；同时更新 `presetMenuCursor_`。
  - `WM_KEYDOWN`：Esc 优先级 **菜单 → 编辑态 → 关窗**；`handlePresetMenuKey` 支持 Up/Down/Enter；`WM_MOUSEWHEEL` 菜单内滚动弹层、表单内滚动表单、否则原有列表滚动。
  - `drawPresetBar()` 已不再绘制菜单（只画 combo+管理按钮，注释说明）。
- **T1.2**：
  - `setActivePresetField()`：`if (!flagsFocused_) syncLegacyFlagsFromActivePreset();` 且 `notifyPresetsChanged(flagsFocused_)` 节流（150ms）；`setBuildPresets()`/`setCustomFlags()`/`setFlagsText()` 编辑期间不清缓冲。
  - 编辑生命周期：`focusPresetField` 提交旧栏；`commitActiveEdit`（#L691）在失焦/切栏/Tab/Enter/切预设/关闭/确定时把 `editing buffer → BuildPreset → syncLegacy → 立即通知宿主`；`cancelActiveEdit`（#L726）用 `editOriginal_` 还原（Esc）；`insertEditText`（#L740）统一 WM_CHAR/IME/剪贴板插入。
  - `handleClipboardShortcut`（#L771）：UTF-16 Win32 剪贴板 `OpenClipboard/GetClipboardData(CF_UNICODETEXT)/SetClipboardData`，Ctrl+C/V/X（粘贴过滤控制字符），失败静默不崩。
  - `drawPresetComboText`（#L1326）：`kFocusRename` 时在 `presetComboRect_` 内绘制编辑串、全选底色（accent 35%）、插字光标、IME `composition_`；`presetComboDisplayText()` 同步返回编辑串（测试可见性）。
  - `drawPresetForm`（#L1500）：`pushClip(formRect_)` + `formScroll_` 纵向滚动 + 右侧细滚动条；聚焦字段绘制 `editingBuffer_`（空格/引号实时可见）；`ToolchainId` 行显示“跟随活动工具链/具体工具链名 ▼”。
  - IME 锚点：`WM_IME_STARTCOMPOSITION` 字段态 `inputRect_.left + kFormLabelWidth + 8`，重命名态 `+10`；`WM_IME_COMPOSITION` 走 `insertEditText`。
  - `VK_DELETE`：`flagsSelectAll_` 时整栏清空；`VK_TAB` 提交后跳下一条文本字段。
  - `PresetField::ToolchainId`：`PresetFieldStringFor`/`toolchainChoiceIds`/`cycleToolchainField`，`clickPresetForm` 点击循环选择。
- **T1.3 配合**：`paint()` 顶层顺序、`openPresetMenuForCapture()`（#L1928）。

### 2.3 `src/ui/SettingsTab.cpp`（+53/-12）
- `switchActivePreset()`（#L184）删除紧随 `onActivePresetChanged` 的 `onBuildPresetChanged(buildDebugPreset_)`（自定义预设不再被 Debug/Release 覆盖回弹）。
- 胶囊布局（#L745）：删除 `maxPills=4` 与 `"+N"` 截断，按 `content.right` 自动折行（行距 38 DIP），`管理预设…` 跟随最后一行；`recordContentRow`/`cursor.advance` 按实际行数结算。
- T4.1（#L907）：`ActionFontDropdown` 命中但 `fontDropdownRect_.empty()` 时直接返回（不弹菜单、无 (0,0) 弹窗）。

### 2.4 `src/toolchain/CompilerFlagPolicy.cpp`（+4/-1）
- `optimizationFlagFor()` #L267：MSVC `Oz → /O1`（最小体积；v1.4.0 误映射 `/O2`），GCC/Clang 保持 `-Oz`。

### 2.5 `src/ui/MainWindowCommands.cpp`（+66/-17）
- 匿名 namespace 新增 `RunExecutableWithActivePreset()`（#L98）：取**当前活动预设**的 `runArguments/runEnvVars/runWorkingDir/subsystem`，相对 `runWorkingDir` 相对 exe 目录解析（与 `BuildManager::runBuiltArtifact()` 同语义），调用 `BuildManager::runExecutableWithOptions()`。
- `Command::RunLastBuild`（#L628）改为走该 helper；build finished 的 F5 自动运行（#L1928）同样改走 helper。
- `startBuild()`（#L1795）：preset 分支**删除** `target.toolchainId = activeToolchainId_` 覆盖，保留 `makePresetTarget()` 的 `preset.toolchainId`（`BuildManager` L279-L280 会优先 explicit/preset toolchainId）。
- `BuildDebugPreset` / `BuildReleasePreset`（#L649/#L671 附近）：切换后若 `active->toolchainId` 非空，同步 `activeToolchainId_`、`buildManager->setActiveToolchainId()`、`settings.toolchainActiveId`。
- 未触碰 goToDefinition/quickjump 相关函数；已 send_message lead “MainWindowCommands done”，quickjump 补丁可应用。

### 2.6 测试文件
- `tests/ui/ui_build_preset_management_test.cpp`（+442/-?）：
  - 既有 SettingsTab 胶囊用例改为断言 `presetCalls==0`（去回弹）。
  - 新增 10 个 `v141` 用例：下拉 2 项上翻（9 断言）、10 项滚动第 9/10 项可选+Up/Enter（15）、点击仲裁二次点击只关闭/外部消费/命中项选中（15）、hover 遮罩（7）、11 字段连续输入含空格引号（285）、重命名实时可见+原子提交+Esc 还原+空名保护（28）、UTF-16 剪贴板 Ctrl+V/C/X（8，机器级剪贴板被并发进程占用时 SKIP 不误报）、toolchainId 行（10）、8 胶囊折行不回弹（26）、字体空锚点不变量（5）。
- `tests/unit/core_build_preset_test.cpp`（+57/-3）：默认 Debug 无 `_DEBUG`（冷启动/迁移）；`-L`/`-l`/`/LIBPATH:`/`/link`/`/DEBUG:FULL` 迁移分类；引号+Windows 反斜杠 `SplitFlagText(JoinFlagText(tokens))==tokens` 往返。
- `tests/unit/toolchain_build_preset_test.cpp`（+133）：`Oz→/O1`、`-L` 在 `-l` 前且都在源文件后（GCC/MSVC）、Debug 计划无 `/D_DEBUG`、`/link` 恰好一次、`makePresetTarget` 透传 toolchainId+run 全字段。

## 3. 真实构建与测试输出（未编造）

配置（lead 的预置改动保留）：
```
cmake -S . -B build/preset -G "Visual Studio 18 2026" -A x64 \
  -DNPIDE_BUILD_TESTS=ON -DNPIDE_GRAMMAR_P1=ON -DNPIDE_GRAMMAR_COMPRESS=ON \
  -DCMAKE_CONFIGURATION_TYPES=Debug -DNPIDE_PYTHON=<python.exe>
...
--   tests             : ON
--   source dir        : D:/DSh workspace/NotePad-LiteIDE
-- Configuring done (22.5s)
-- Generating done (0.3s)
-- Build files have been written to: D:/DSh workspace/NotePad-LiteIDE/build/preset
```
构建：
```
cmake --build build/preset --config Debug --parallel 6 --target npide_test_core npide_test_toolchain npide_test_ui
→ exit 0；npide_test_core.exe / npide_test_toolchain.exe / npide_test_ui.exe 全部链接成功
```
最终三目标 ctest（安静环境，日志 `_logs/r10/_logs_ctest_all3_final.log`）：
```
Test project D:/DSh workspace/NotePad-LiteIDE/build/preset
    Start 1: npide_test_core
1/3 Test #1: npide_test_core ..................   Passed   12.52 sec
    Start 7: npide_test_toolchain
2/3 Test #7: npide_test_toolchain .............   Passed    6.93 sec
    Start 8: npide_test_ui
3/3 Test #8: npide_test_ui ....................   Passed    5.18 sec

100% tests passed, 0 tests failed out of 3
```
套件明细（直接运行 exe）：
```
npide_test_core      : All tests passed (967658 assertions in 125 test cases)
npide_test_toolchain : All tests passed (839 assertions in 60 test cases)
npide_test_ui        : test cases: 167 | 166 passed | 1 skipped
                       assertions: 7701 | 7701 passed
                       (skip = ui_binary_size_test release-only size gate，非本包)
```
本包新增用例单独运行（`npide_test_ui.exe <name> -r compact`，逐条真实输出）：
```
ToolchainDialog preset dropdown flips upwards above the action row        => All tests passed (9 assertions in 1 test case)
ToolchainDialog preset dropdown scrolls instead of dropping the 9th+ ...  => All tests passed (15 assertions in 1 test case)
ToolchainDialog preset dropdown click arbitration never leaks or self-locks=> All tests passed (15 assertions in 1 test case)
ToolchainDialog popup clears every underlying hover (no double highlight) => All tests passed (7 assertions in 1 test case)
ToolchainDialog field editor keeps every keystroke (spaces, quotes)       => All tests passed (285 assertions in 1 test case)
ToolchainDialog inline rename is visible and commits atomically           => All tests passed (28 assertions in 1 test case)
ToolchainDialog inline editor clipboard hotkeys keep UTF-16 text          => All tests passed (8 assertions in 1 test case)
ToolchainDialog preset toolchainId row selects a per-preset toolchain     => All tests passed (10 assertions in 1 test case)
SettingsTab wraps every preset pill and never rebounds to Debug/Release   => All tests passed (26 assertions in 1 test case)
SettingsTab never opens the font dropdown against an empty anchor         => All tests passed (5 assertions in 1 test case)
```
core/toolchain 新增用例（单独 filter）：
```
Legacy -L directories and -l libraries migrate to distinct fields  => All tests passed (16 assertions in 1 test case)
Quote-aware flag tokenizer keeps quoted paths intact               => All tests passed (13 assertions in 1 test case)
Oz maps to MSVC /O1 and GCC -Oz (size over speed)                  => All tests passed (4 assertions in 1 test case)
```
> 说明：过程中出现过**并发跑测试导致的环境性 flaky**（非代码缺陷）：`ui_popup_interaction_test.cpp`/`ui_hotkeys_test.cpp` 的弹出菜单焦点用例在 editor-fix/agent/acp 工作包同时跑 `npide_test_ui` 时偶发 `id=0`；`core_piece_table_test.cpp(770)` 也曾在并发构建/测试时偶发。其它进程结束后单跑与最终 ctest 均 100% 通过（日志：`_logs/r10/_logs_ctest_ui3.log`、`_logs/r10/_logs_ctest_all3_final.log`）。

## 4. lead 接线点 / 跨文件依赖
1. **core/Settings.cpp（lead 所有）**：lead 本轮新加的 `SplitFlagText()` 双引号 `escaped` 逻辑曾把所有 Windows 路径反斜杠吞掉（`\P`/`\S` 被删），与 `JoinFlagText()` 不对称；已 send_message 提供证据+最小补丁（只反转义 `\"`，其余 `\x` 原样保留），lead 已修复。本包 core 测试的 `Quote-aware flag tokenizer...`（13 断言）覆盖该回归。
2. **`ToolchainDialog::openPresetMenuForCapture()`**：已在 hpp/cpp 就绪并告知 lead，供 MainWindow `--open-toolchain-presets` 截图钩子在 show 之后调用（会 commit 编辑、置 `presetMenuOpen_=true`、滚动复位、光标定位 active、layout+Invalidate）。
3. **`MainWindowCommands.cpp`**：本包编辑已收口（`RunExecutableWithActivePreset` 在文件顶部匿名 namespace，`PathFromUtf8` 之后），lead 可直接应用 quickjump 的 `goToDefinition` 补丁；如需我再次修改会先沟通。
4. **截图验收（RAC-72）**：真实 Direct2D 像素/实机点击由 lead 的截图矩阵验证；本包提供确定性几何/仲裁接缝并已单测覆盖（像素截图不在本包自动化内）。

## 5. 风险与未覆盖项
- **无真实窗口的自动化**：`WM_KEYDOWN/WM_MOUSEMOVE/WM_CHAR/WM_IME_*` 的消息分发路径未在单测中直接注入（测试通过 `commitActiveEdit/insertEditText/updateHoverForTest/handlePresetMenuKey` 接缝验证同一实现函数）。实际消息路径需截图/实机点击回归（lead RAC-72 截图矩阵）。
- **工具链下拉 `toolchainId` 行的真实点击选择**：逻辑（cycleToolchainField + 显示名解析）已实现并测模型，UI 点击路径未单测（依赖 snapshot 中的真实工具链列表）。
- **剪贴板是机器级共享资源**：UI 测试在并发进程占用剪贴板时 SKIP（不误报），实际编辑器行为已按 UTF-16 实现。
- **并发测试环境 flaky**：如上，非本包代码问题；建议 CI 上三目标串行跑（或各自独立 ctest 进程不并发）。
- 未改版本号 / 未 commit；工作树保留 lead 预置的 `core/Settings`、`AcpSettings`、CMake 等改动。

## 6. 验收对照（RAC-72 / RAC-73）
- RAC-72 ①：2 项与 10 项场景几何单测已覆盖（上翻不被按钮盖住 / 第 9、10 项可滚动选中 / 二次点击可关闭 / 点外不穿透 / 无双悬停）✅；实机截图由 lead 钩子采集。
- RAC-72 ②：11 个文本/列表字段连续输入（含空格、引号、Windows 路径反斜杠）不丢失、内联重命名实时可见可提交 ✅。
- RAC-72 ③：SettingsTab 点击第 3/5/6 个自定义预设不回弹（`onBuildPresetChanged==0`，活动 id 保持）✅。
- RAC-73 ①：默认 Debug 无 `_DEBUG`（core + toolchain 计划双断言）✅；② F5/Ctrl+F5 透传 `toolchainId/runArguments/runEnvVars/runWorkingDir/subsystem`（`makePresetTarget`+`runExecutableWithOptions` 链路）✅；③ `-L`/`-l`/`/link`/`Oz`/引号转义断言全绿 ✅。
