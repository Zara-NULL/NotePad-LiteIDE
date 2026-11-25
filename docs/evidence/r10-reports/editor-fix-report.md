# T4.1 编辑器侧 editor-fix 报告（v1.4.1 / 十次审查 R10）

- 任务：共享任务 `task-51`（T4.1 编辑器侧）
- 依据：`39-十次审查-漏洞报告单.md` §2.3 `UI-R10-01`（第 2/3/4 点）；`40-十次审查-修改意见.md` §2.3.2；`41-十次审查-修改任务表.md` `T4.1`；`42-十次审查-修改需求单.md` `BR-90` / `RAC-81`
- 仓库：`D:\DSh workspace\NotePad-LiteIDE`，基线 `git HEAD=0d79423`（v1.4.0），只做本地修改，未 commit/checkout/reset，未改版本号
- 构建目录：仅 `build/editor`（未触碰其他 `build/*`）

## 0. 结论

| # | 缺陷 | 状态 | 证据 |
|---|------|------|------|
| 1 | `Undo/Redo` 破坏折叠（`UI-R10-01` 第 2 点） | 已修复 | 新增用例 480 次 undo/redo 往返后 5 处折叠行号仍正确且不消失 |
| 2 | 注释/字符串内触发同名符号高亮（第 3 点） | 已修复 | 光标在 `//` 行注释、`/* */` 块注释、`"..."` 字符串内时 `symbolHighlightCount()==0` |
| 3 | 撤销整段 Snippet 后幽灵槽劫持 Tab（第 4 点） | 已修复 | 整段撤销后 `snippet_.active=false`、slot 清空，Tab 正常缩进；文档回退到空串同样关闭会话 |
| 4 | 3 组纯模型测试 | 已交付 | `tests/ui/ui_fold_model_test.cpp`、`ui_snippet_session_test.cpp`、`ui_xref_signature_test.cpp` |

本工作包的新增/相关用例全部真实运行通过；`ctest -R npide_test_ui` 最终 **100% tests passed, 0 tests failed out of 1**（167 cases / 165 passed / 1 skipped；skip 为 Debug 下预期的 release-only 体积门禁用例）。期间曾观察到其他工作包用例的顺序相关 flakiness（build-preset 的剪贴板用例），复跑通过，与本包改动无关，详见 §3.4。

## 1. 缺陷核实（修复前 HEAD 源码证据）

### 1.1 Undo/Redo 破坏折叠

- `src/editor/TextDocument.cpp#L619-L643`（HEAD）：`undo()/redo()` 在恢复缓冲后发出**不透传任何区间的**变更：
  `DocumentChange{0, 0, 0, oldRevision, newRevision, true}`（offset/removed/inserted 全 0，仅 `undoRedo=true`）。
- `src/ui/EditorViewport.cpp#L2078-L2148`（HEAD）`compensateFoldsForChange()`：
  - `delta = newLineCount - lastKnownLineCount_`；
  - `offset = change.offset` → 恢复时恒为 0 → `insertedLines = 0`、`positionAt(0)` → `editLine = 0`；
  - `removedLines = max(0, insertedLines - delta)` = `max(0, -delta)`；
  - 于是 `mapLine()` 把所有折叠（无论位于变更之上还是之下）统一按 `delta` 平移，折叠内部被聚到第 0 行附近；撤销一次会移动所有折叠，撤销到恢复处会把折叠销毁。即报告所述「把它当第 0 行起编辑使 foldedRegions_ 整体错位/销毁」完全成立。
- 注：修复前的失败运行未能取得——第一次 `npide_test_ui` 构建被其他 agent 在途文件阻塞（`MainWindow.cpp(927) C2397`、`SettingsTab.cpp(785) C2065`，均非本包文件）；构建打通后直接验证修复后行为。缺陷判定以上述 HEAD 逐行代码证据为准，新增用例断言的正是旧逻辑必然算错的线路（撤销尾行插入时旧逻辑把 5 处折叠整体 -1：36→35、28→27…）。

### 1.2 注释/字符串内触发符号高亮

- `src/ui/EditorViewport.cpp#L1589-L1641`（HEAD）`refreshSymbolHighlights()`：
  - `wordAtCaret()` 直接取原始行文本中光标所在词；
  - `BlankCommentsAndStrings()` 掩码只用于**扫描 occurrence**（L1600-L1605、L1623-L1631）；
  - 光标本身位于注释/字符串内时没有判定，`word="count"` 时仍把文件里所有真实代码中的 `count` 收进 `symbolOccurrences_`，即报告「光标在注释/字符串内仍高亮全文件标识符」。
- HEAD 中无任何对 caret token 与掩码比较的代码。

### 1.3 Snippet 撤销幽灵槽

- `src/ui/EditorViewport.cpp#L1714-L1720`（HEAD）`syncSnippetSlotsForChange()` 对 `fromUndoRedo` 的零长度变更直接 `return`，交给 `syncSnippetSlotsAfterTextRestore()`（L1767-L1790）做前后文本 diff 重映射。
- 整段撤销插入时 diff 为 `removed=insertLen, inserted=0`，`remapSnippetSlotsForChange()` 把所有槽映射到 `[editStart, editStart)`，**但不结束会话**（HEAD 无 `endSnippetSession()` 调用、无退化槽判定）。
- `src/ui/EditorViewport.cpp#L3195-L3211`（HEAD）`VK_TAB` 分支只看 `snippet_.next < slots.size()` 就跳入下一个槽，因此会跳进 `[pos,pos)` 幽灵槽，且不产生任何文本/缩进。
- 文档回退到空串时同理：槽全坍缩、会话仍 active。

## 2. 修改内容

### 2.1 `DocumentChange` 增加真实可还原区间（`src/core/Types.hpp`）

> 说明：`DocumentChange` 定义在 `src/core/Types.hpp`（不在任务给出的文件清单中，但任务明确要求「DocumentChange 增加真实可还原区间」，且该结构体外无其他 core 改动）。仅追加字段，向后兼容；其他使用方（`DocumentAnalyzer::notifyChange` 等）仍只读原字段。

`src/core/Types.hpp#L69-L88` 新增：

```cpp
bool restoreRangeValid = false;   // undo/redo 是否带真实区间（超限缓冲为 false）
Size firstRestoredLine = 0;       // 受影响区间首行（恢复前文档行号）
Size lastRestoredLine = 0;        // 受影响区间末行（恢复前文档行号，含）
long long lineDelta = 0;          // newLineCount - oldLineCount
```

### 2.2 `TextDocument::undo()/redo()` 填充真实区间（`src/editor/TextDocument.cpp`）

- `#L125-L191` 新增匿名命名空间辅助：
  - `kMaxRestoreRangeBytes = 8 MiB`：超过则保持旧 opaque 变更（避免大文件 undo 再复制两份全量文本）；
  - `CountLineBreaks()`：与 PieceTable 行索引一致（`\n` 与孤立 `\r`）；
  - `ComputeRestoreRange()`：用**前后缓冲公共前缀/后缀**求出最小还原区间（offset/removedLength/insertedLength），等价于 undo group 中真实 `TextEdit` 的并集外包；
  - `FillRestoreLineRange()`：由恢复前文本与被删字节计算 `firstRestoredLine/lastRestoredLine/lineDelta`。
- `#L685-L743` `undo()` / `redo()`：恢复前抓取 `beforeText`/`beforeLineCount`，恢复后计算并填入上述字段；不再发出 `{0,0,0}`。8 MiB 以下文档一次性给出真实区间。
- 未改 `PieceTable`（任务写作用域不含 core 实现）；undo group 的 `TextEdit` 未暴露，故用前缀/后缀差分为等价实现。

### 2.3 EditorViewport 折叠按真实区间重映射（`src/ui/EditorViewport.cpp`）

- `#L2124-L2203` `compensateFoldsForChange()`：
  - 新增 `exactRestore = change.undoRedo && change.restoreRangeValid` 分支，直接以 `firstRestoredLine / lastRestoredLine / lineDelta` 做 O(1) 重映射：**变更上方折叠保留、内部折叠聚合到 `first` 且末端按 `last+delta` 重锚、下方折叠按 net delta 平移**；
  - O(1) 分支跳过旧逻辑的整文档 `buffer().text()` 扫描；
  - 普通编辑路径行为与 v1.4.0 完全一致（`shift = delta`，逻辑保留）。
- `#L2778` `onDocumentChanged()` 记录 `lastRestoreRangeValid_`，供 `undo()/redo()` 判断是否还需旧文本 diff fallback。
- `#L2984-L3040` `undo()/redo()`：真实区间可用时不再重复做 `beforeText/afterText` diff 重映射（避免双重 remap）；仅 opaque 恢复保留旧 fallback。

### 2.4 注释/字符串内不触发符号高亮

- `#L1589-L1618` `refreshSymbolHighlights()`：在 `BlankCommentsAndStrings()` 之后、扫描之前，按光标所在行定位 token 首字节偏移（`lineStart + tokenStart`），与掩码文本逐字节比较；若掩码把该字节替换为空格（位于注释/字符串字面量内）→ 立即 `return`，`symbolOccurrences_`/`symbolHighlightWord_` 保持清空。
- 正常代码 token 不受影响；已有 v1.4.0 用例（代码 token 仍高亮 2 处）继续通过。

### 2.5 Snippet 整段撤销结束会话（幽灵槽）

- `src/ui/EditorViewport.hpp`：`SnippetSession` 增加 `insertStart`、`insertedText` 基线（`#L548-L561`）；新增 `endSnippetIfInsertionReverted()` 声明与 `lastRestoreRangeValid_` 成员。
- `#L3059-L3063` `insertCompletion()`：记录 `insertStart = insertAt`、`insertedText = insert`。
- `#L1786-L1800` `remapSnippetSlotsForChange()`：同步映射 `insertStart`，使基线在编辑/撤销中始终指向片段起点。
- `#L1823-L1842` `endSnippetIfInsertionReverted()`：当**所有槽退化（`end<=start`）且插入块文本已不在**基线位置时 → `endSnippetSession()`（清空 slots）；若插入块仍完整存在（例如撤销的是占位符内的一次改写）→ 保留会话。
- `#L2784-L2788` `onDocumentChanged()`（真实区间恢复）与 `undo()/redo()` 的 opaque fallback 路径都会调用该函数。
- `#L3281-L3305` `VK_TAB` 防御：会话存在但**没有任何 live slot** 时先 `endSnippetSession()`，再落到正常缩进逻辑，任何路径都不会跳入 `[pos,pos)` 退化空槽。

### 2.6 未触碰的 T4.1 其余项

按写作用域：`MainWindowCommands.cpp`（`restoreDefaultShortcuts()` 热清除）、`SettingsTab.cpp`（空字体锚点禁点）由 lead / preset-ui 负责，本包未改；未改 CMake/版本号。

## 3. 测试（真实运行）

### 3.1 新增/扩展用例

- `tests/ui/ui_fold_model_test.cpp`「Undo and redo keep five collapsed folds anchored」：
  折叠 5 处 → 上方插 2 行 → 第二个折叠体内插 2 行 → 第四个折叠内 1 行替换为 2 行 → 末尾追加 1 行，逐步断言折叠起点与隐藏行数；再逐层 undo 4 步/redo 4 步断言每步精确行号；随后 **60 轮 × 8 次 = 480 次 undo/redo**，每轮断言 5 处折叠行号/隐藏行数不变、上限 8 disk；最后撤销到初始仍为原始 5 处折叠，历史耗尽后再 undo 折叠不漂移。
- `tests/ui/ui_snippet_session_test.cpp`「Undoing the whole snippet insertion closes the ghost session」：插入 `add(${1:left}, ${2:right})$0` 后一次 undo → 文档回到 `"\n"`、会话关闭、slot 清空；redo 恢复文本但会话保持关闭；再 undo 后按 Tab 走缩进（文档变长、光标前移），不跳幽灵槽。
- 同文件「Undoing a snippet inserted into an empty document closes it」：空文档插入片段后 undo 回到空串，会话关闭，Tab 正常缩进。
- `tests/ui/ui_xref_signature_test.cpp`「Symbol highlights stay off when the caret is inside a comment or string」：光标在 `// count again count` 与 `"count"` 内 → 高亮词/计数为 0；回到代码 token → 恢复 2 处。
- 同文件「Symbol highlights stay off inside a block comment token」：块注释内 0 处；代码内 2 处。

### 3.2 构建

```bash
cmake --build build/editor --config Debug --parallel 6 --target npide_test_ui
```
真实结果：

```
  npide_test_ui.vcxproj -> D:\DSh workspace\NotePad-LiteIDE\build\editor\tests\Debug\npide_test_ui.exe
```

（首次构建曾因其他 agent 在途文件 `MainWindow.cpp(927) C2397`、`SettingsTab.cpp(785) C2065` 失败；对方修复后重试成功。本包首次测试编译错误（对返回 void 的 `viewport.undo()/redo()` 误用 REQUIRE，C2171/C2440/C2676）已修复并重新构建通过，已通知 lead/preset-ui/quickjump「ui tests compile green」。）

### 3.3 Catch2 定向运行（本包范围）

```
$ ./build/editor/tests/Debug/npide_test_ui.exe "[fold],[snippet],[xref]"
All tests passed (2741 assertions in 38 test cases)
```

5 个新增用例逐个运行（真实输出尾部）：

```
Undo and redo keep five collapsed folds anchored        -> All tests passed (2110 assertions in 1 test case)
Undoing the whole snippet insertion closes the ghost session -> All tests passed (16 assertions in 1 test case)
Undoing a snippet inserted into an empty document closes it  -> All tests passed (10 assertions in 1 test case)
Symbol highlights stay off when the caret is inside a comment or string -> All tests passed (12 assertions in 1 test case)
Symbol highlights stay off inside a block comment token -> All tests passed (6 assertions in 1 test case)
```

### 3.4 `ctest`（真实摘要，最终态）

```
$ cmake --build build/editor --config Debug --parallel 6 --target npide_test_ui
  agent_panel_quick_settings_test.cpp
  npide_test_ui.vcxproj -> D:\DSh workspace\NotePad-LiteIDE\build\editor\tests\Debug\npide_test_ui.exe

$ ctest --test-dir build/editor -C Debug -R npide_test_ui --output-on-failure
Test project D:/DSh workspace/NotePad-LiteIDE/build/editor
    Start 8: npide_test_ui
1/1 Test #8: npide_test_ui ....................   Passed    7.76 sec

100% tests passed, 0 tests failed out of 1
Total Test time (real) =   7.76 sec
```

Catch2 全量运行摘要（同一二进制）：`test cases: 167 | 165 passed | 1 skipped`（skip = `ui_binary_size_test.cpp(69)`「size gate is enforced for optimised release builds only」，Debug 预期跳过）。

- 本包 `[fold],[snippet],[xref]` 过滤：`All tests passed (2741 assertions in 38 test cases)`；`[v141]`（含其他工作包新增用例）：`All tests passed (2691 assertions in 25 test cases)`。
- 说明：构建过程中曾遇到 **其他 agent 在途测试**（agent-panel 的 `agent_panel_quick_settings_test.cpp(218)`）导致整目标失败，对方修复该测试后重编译即 100% 通过；另在直接运行 exe 时偶见 `ui_build_preset_management_test.cpp(678/679)` 剪贴板/编辑缓冲断言随跨用例状态污染失败，ctest 复跑通过，两种现象都不涉及本包 5 个文件与 3 类修复路径，已如实记录。

## 4. 风险与后续建议

1. **>8 MiB 文档的 undo/redo 仍是 opaque 区间**：折叠补偿退回旧 delta 逻辑（只影响超大文件折叠、不崩溃）。若后续允许改 `src/core/PieceTable`，暴露 undo group 的 `EditRecord`/区间即可 O(1) 精确化并去掉 8 MiB 拷贝。
2. **运行时成本**：≤8 MiB 文档每次 undo/redo 多一次 `buffer().text()` 拷贝 + 前后缀比较（O(n)）；由于 `EditorViewport::undo()/redo()` 本来就会触发 `DocumentAnalyzer::notifyFullReload()`（整棵语法树重解析，代价更高），实测 ui 套件 7 秒级不受影响。折叠重映射本身由 O(n) 文本扫描降为 O(折叠数)。
3. **体积**：`DocumentChange` 由 48B 增至 72B，仅以 const 引用传递，`DocumentAnalyzer` 的 `pendingChanges` 上限 64 条 → 常驻 +~1.5KB；新增代码无模板实例化/新容器（复用 `std::string`/`std::map`），估算 `.text` 增量 <5KB，最终由 lead 的 6,500 KB 门禁实测确认。
4. **未覆盖**：真实窗口下的折叠点击/Tab 交互未做 GUI 冒烟（任务要求纯模型测试，且本包未启动 GUI）；`toggleComment` 等多编辑 undo group 的真实区间为前缀/后缀外包（对折叠重映射是保守正确：内部折叠聚合、外部不漂移），未做逐折叠单测。
5. 全 `npide_test_ui` 现已 100% 通过；但其他工作包的少量用例存在跨用例状态污染/顺序相关的偶发 flakiness（如 build-preset 的剪贴板断言），建议其用例内先清空剪贴板/隔离状态，避免三配置签发时偶发红。
