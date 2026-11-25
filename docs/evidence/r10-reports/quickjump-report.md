# quickjump 工作包报告（T3.4 / UI-R10-02 / BR-92 / RAC-83）

- 任务：shared task `task-49`（Owner: quickjump）
- 依据：`39-十次审查-漏洞报告单.md` §0.4 / §2.1、`40-十次审查-修改意见.md` §1.4、`41-十次审查-修改任务表.md` T3.4、`42-十次审查-修改需求单.md` BR-92 / RAC-83
- 仓库：`D:\DSh workspace\NotePad-LiteIDE`（基线 git HEAD=`0d79423` = v1.4.0）
- 写作用域：`src/ui/QuickJumpPopup.{hpp,cpp}`、`tests/ui/quickjump_layout_test.cpp`（新增）。未改 MainWindow.hpp/.cpp、MainWindowCommands.cpp、CMake/cmake、其他 agent 文件。

## 1. 缺陷核实（真实存在，file:line 为 git HEAD 0d79423 原始行号）

| 报告断言 | 复核结论 | 证据（HEAD 原文） |
|---|---|---|
| 弹窗固定宽度 470 DIP | 属实 | `QuickJumpPopup.cpp:19` `constexpr float kPopupWidth = 470.0f;`，`reflow()` 用 `std::min(kPopupWidth, ...)`（L114） |
| `detailWidth` 按未截断全文实测，无上限 | 属实 | L348-L350 `fonts_->measureWidth(item.detail, ...) + 16.0f` |
| 左栏被压到 10 DIP 保底 | 属实 | L351 `labelWidth = std::max(10.0f, rowRect.right - rowTextLeft - detailWidth - 8.0f)` |
| 右栏负 X 倒灌、无 clip/省略号 | 属实 | L375-L381 `RectF::FromXYWH(rowRect.right - detailWidth, ...)` + `context.drawText(...)`；`rowRect.right - detailWidth` 在 detail 宽 550+ 时远小于 `rowRect.left`，即从弹窗左侧外开始铺，压盖 badge 与左栏 |
| Backspace 只删 1 字节 | 属实 | L437-L442 `filter_.pop_back()`（UTF-8 中文被拆成半字节） |
| `refilter()` 只搜 `label` | 属实 | L136 仅 `str::FuzzyMatch(items_[i].label, ...)` |
| `reflow()` 用 `items_.size()` 算高 | 属实 | L110-L111 `std::min(kMaxVisibleRows, static_cast<int>(items_.size()))` |
| 滚轮未转发（MainWindow 侧缺调用） | 属实 | `QuickJumpPopup::handleMouseWheel()` 已存在（L505-L510），但 `MainWindow.cpp:2308-2339 onMouseWheel()` 无任何 `quickJump_` 分支 |
| 候选缺 `:行号`、detail 用绝对路径 | 属实 | `MainWindowCommands.cpp:2023 item.label = ShortPathLabel(file); item.detail = detail;`（detail 由 L2032-L2034 / L2073 传 `record.file` / `path` 绝对路径） |
| 顺带发现（同类隐患） | 修复 | `handleKeyDown()` L418 `VK_NEXT` 在 `filtered_` 为空时算出 `selected_=-1`，随后 `scroll_=-1`，`paint()` 以 `filtered_[size_t(-1)]` 取项（潜在越界读）。已一并钳位 |

## 2. 改动清单（仅 2 个生产文件）

### `src/ui/QuickJumpPopup.hpp`
- 新增纯函数 / 常量（供 paint 与单测共用，不破坏既有公共 API）：
  - `struct RowColumns { labelWidth; detailWidth; detailLeft; }`
  - `static RowColumns ComputeRowColumns(float rowTextLeft, float textRightLimit, float measuredDetailWidth)`
  - `static std::string EraseLastCodePoint(const std::string&)`（UTF-8 整码点退格）
  - `static bool ItemMatchesFilter(const PopupItem&, const std::string&)`（label+detail 双栏匹配）
  - `static std::string CompactDetailPath(fileUtf8, workspaceRootUtf8, container)`（工作区相对目录 + 容器前缀 + U+2026 中段省略）
  - `kColumnGap=12 / kScrollbarReserve=8 / kMinLabelWidthFloor=140 / kMinLabelWidthRatio=0.42 / kPopupWidthRatio=0.52 / kPopupMinWidth=480 / kPopupMaxWidth=680`
  - `int firstVisibleIndex() const`（滚动窗口顶索引，只读，供滚轮/键盘回归测试）
- `PopupItem` 等既有契约、`show/handleXxx` 签名全部未变。

### `src/ui/QuickJumpPopup.cpp`
1. **双栏列宽预算（P0 核心）**
   - `ComputeRowColumns()`：`available = max(0, textRightLimit - rowTextLeft)`；左栏 `minLabelWidth = max(140, available*0.42)`；右栏上限 `maxDetailWidth = max(0, available - minLabelWidth - 12)`；`detailWidth = min(实测宽, maxDetailWidth)`；`labelWidth = max(0, available - detailWidth - gap)`；`detailLeft = rowTextLeft + labelWidth + gap`（永远为正、永远 ≥ `labelRect.right + 12`）。
   - `paint()` 行渲染（L394 起）：`measuredDetailWidth = fonts_->measureWidth(item.detail, uiSmall())`（去掉旧 `+16` 与“无上限”），`rightLimit = rowRect.right - kScrollbarReserve`；`labelRect` 用预算后的 `labelWidth`；右栏 `detailRect = FromXYWH(columns.detailLeft, rowTop, columns.detailWidth, rowH)`，`pushClip(detailRect)` + **`drawTextEllipsis(..., LEADING, CENTER)`** 严格裁剪——旧 `rowRect.right - detailWidth` 负 X 路径已彻底删除。
   - `paint()` 列表：`scrollbarVisible = filtered_.size() > visibleRows_` 时统一预留 8 DIP 右侧安全距并绘制滚动条；行循环加 `index < 0` 防御。
2. **弹窗宽度自适应**：`reflow()` 用 `clamp(windowBounds.width()*0.52, 480, 680)`，再 `min(target, max(220, windowBounds.width()-24))` 兜底小窗不越界（原 470 固定宽删除）。
3. **动态缩高**：`reflow()` 的 `visibleRows_` 改由 `max(1, filtered_.size())` 计算（不再用 `items_.size()`）；`show()` 改为先 `refilter()`（内部末尾 `reflow()`），避免初始高度错；`refilter()` 在 `reflow()` 之后钳位 `scroll_`。
4. **筛选双栏匹配**：`refilter()` 改用 `ItemMatchesFilter()`（label 或 detail 任一 FuzzyMatch 命中）。
5. **UTF-8 整码点退格**：`handleChar(0x08)` → `EraseLastCodePoint()`（`Utf8PrevCodePoint` 回退整序列，中文/emoji 不被拆坏）。
6. **选中项自动滚动可见**：`handleKeyDown()` 移动后统一钳位 `scroll_`（`0 <= scroll_ <= size-visibleRows`）；`VK_NEXT` 空列表钳位到 0，消除负索引。
7. **候选 detail 构造助手**：`CompactDetailPath()` 相对 `workspaceRoot` 取目录、文件直属根时用根目录名、工作区外回退绝对父目录、容器作 `" · "` 前缀、超 48 码点中段折叠 U+2026（按码点边界切，CJK 安全）。

## 3. 测试

新增 `tests/ui/quickjump_layout_test.cpp`（11 个 test case / 263 assertions，纯模型 + 布局矩形断言，无需真实窗口/D2D）：

1. `QuickJump row budget never lets a long detail reach the left column`：available {340,430,640,900} × detail 实测 {0,120,380,640,2000} 全组合断言
   `labelWidth >= 42%*available`、`labelWidth+detailWidth+gap <= available`、`detailLeft >= rowTextLeft+labelWidth+12`、`detailLeft > rowTextLeft`、`detailLeft+detailWidth <= rightLimit`。
2. `QuickJump 680 DIP popup ellipsizes the 600+ DIP catch2 path without overlap`：按弹窗 680 DIP 实际几何（rowTextLeft=30、rightLimit=670、detail 640）断言 `labelWidth==268.8`、`detailWidth==359.2`、`detailLeft==labelRect.right+12`、右界不越 670、`detailWidth < 实测宽`（省略号触发）。
3. `QuickJump tiny text area degrades to zero detail width, never negative X`：available 0/12/40/100/151 均无负宽/负 X。
4. `QuickJump popup width follows the window ...`：1400→680 DIP、900→480 DIP、500 小窗→476 DIP 且 `bounds.right <= window.right-8`、`bounds.left >= window.left+8`。
5. `QuickJump popup height shrinks with filtered_ count`：20 候选高 300 DIP（10 行封顶）→ 输入 `z` 无命中→102 DIP（1 行）→ 退格恢复 300 DIP。
6. `QuickJump filter also matches the detail column`：初始 3 行 146 DIP，输入 `net`（只出现在 detail）→ 2 行 124 DIP；输入 `bet`（只命中 label）→ 1 行。
7. `QuickJump ItemMatchesFilter searches label and detail`：label / detail / 大小写 / 空串 / 无命中。
8. `QuickJump candidate detail uses workspace-relative directory`：`D:\ws\src\ui\a.cpp`→`src\ui`；根下文件→`ws`；工作区外→`C:\other\lib`；容器前缀→`MyClass · src\ui`；`D:\工作区\源码\文件.cpp`→`源码` 且 UTF-8 合法。
9. `QuickJump long candidate detail folds its middle with U+2026`：深层 catch2 路径折叠后含 U+2026、比原文短、保留尾部 `deep`、UTF-8 合法。
10. `QuickJump wheel and keyboard keep the selected row inside the viewport`：弹窗内滚轮返回 true 且滚动 0→3、弹窗外返回 false 且背景滚动未动；12×↓ 后 `scroll>=3`、12×↑ 回 0；滚到底/顶钳位 10/0（20 候选 - 10 可见行）。
11. `QuickJump backspace removes whole UTF-8 code points`：`中文x`→退格→`中文`→退格→`中`（1 码点、UTF-8 合法）→退格→空；`a中😀`（4 字节）退格→`a中`；空串安全。

**真实运行结果**：

1. 独立 TU 编译验证（`/W4`，`QuickJumpPopup.cpp` + `quickjump_layout_test.cpp` 零 error）：
   ```
   QuickJumpPopup.cpp
   quickjump_layout_test.cpp
   TUCHECK_OK
   ```
2. **真实 ctest 构建产物内运行本工作包用例（全 PASS）**：
   ```
   $ ./build/quickjump/tests/Debug/npide_test_ui.exe "[quickjump]"
   Filters: [quickjump]
   Randomness seeded to: 3165233533
   ===============================================================================
   All tests passed (263 assertions in 11 test cases)
   ```
3. **真实 ctest 全量最终结果（全绿）**：
   构建：`cmake --build build/quickjump --config Debug --parallel 6 --target npide_test_ui` → `BUILD_EXIT=0`。
   ```
   $ ctest --test-dir build/quickjump -C Debug -R npide_test_ui --output-on-failure
   Test project D:/DSh workspace/NotePad-LiteIDE/build/quickjump
       Start 8: npide_test_ui
   1/1 Test #8: npide_test_ui ....................   Passed    5.06 sec

   100% tests passed, 0 tests failed out of 1

   Total Test time (real) =   5.07 sec
   ```
   同一构建产物直接运行全量用例：
   ```
   test cases:  167 |  166 passed | 1 skipped
   assertions: 7701 | 7701 passed
   ```
   （1 skipped = release-only 体积门禁用例；本工作包 `[quickjump]` 11 cases / 263 assertions 全 PASS。）
   中间曾出现的失败（`ui_build_preset_management_test.cpp`、`ui_hotkeys_test.cpp`、`ui_popup_interaction_test.cpp`）均来自其他工作包在途用例，随其收口已消失，与本工作包无关。

## 4. lead 接线补丁（本工作包不能改，按 §1 要求发给 lead）

### 4.1 `src/ui/MainWindow.cpp`（WM_MOUSEWHEEL → QuickJumpPopup）

插入点：`void MainWindow::onMouseWheel(PointF point, float delta) {` 函数体第一行（当前 `MainWindow.cpp:2308`，在 `// v1.4.0: overlay panels own the wheel while visible.` 之前）。

```cpp
void MainWindow::onMouseWheel(PointF point, float delta) {
    // v1.4.1 (T3.4 / UI-R10-02 / BR-92): the quick-jump popup is the top-most
    // overlay; route the wheel to it first so scrolling its list never leaks to
    // the document underneath. handleMouseWheel() returns false outside bounds,
    // so background scrolling keeps working elsewhere.
    if (quickJump_.visible() && quickJump_.handleMouseWheel(point, delta)) {
        invalidateAll();
        return;
    }
    // v1.4.0: overlay panels own the wheel while visible.
    if (lspPanel_ && lspPanel_->visible() && lspPanel_->onMouseWheel(point, delta)) {
        ...
```

### 4.2 `src/ui/MainWindowCommands.cpp`（goToDefinition 候选格式，preset-ui 完成后应用）

依赖：`QuickJumpPopup.hpp`（MainWindowCommands.cpp 已 `#include`）、`core/PathUtil.hpp`（已 include）、`workspaceRoot_`（MainWindow 成员，`std::filesystem::path`）。无需新增 include。

```diff
@@ void MainWindow::goToDefinition() {
     std::vector<PopupItem> localCandidates;
     const auto appendCandidate = [&localCandidates](const std::string& file, Position position,
                                                     const std::string& kind,
-                                                    const std::string& detail) {
+                                                    const std::string& container) {
         if (file.empty()) return;
         for (const auto& existing : localCandidates) {
             ...
         }
         PopupItem item;
-        item.label = ShortPathLabel(file);
-        item.detail = detail;
+        // v1.4.1 T3.4 / BR-92: keep same-file definitions distinguishable with
+        // ":line"; detail becomes the workspace-relative directory (container
+        // prefix allowed) with a middle ellipsis for deep paths.
+        item.label = ShortPathLabel(file) + ":" + std::to_string(position.line + 1);
+        item.detail = QuickJumpPopup::CompactDetailPath(
+            file, npide::path::PathToUtf8(workspaceRoot_), container);
         item.kind = kind;
         item.file = PathFromUtf8(file);
         item.position = position;
         localCandidates.push_back(std::move(item));
     };
     if (services_->symbolIndex != nullptr) {
         for (const auto& record : services_->symbolIndex->findDefinitions(word)) {
-            appendCandidate(record.file, record.range.start, record.kind,
-                            record.container.empty() ? record.file
-                                                     : record.container + " · " + record.file);
+            appendCandidate(record.file, record.range.start, record.kind, record.container);
             if (localCandidates.size() >= 32) break;
         }
     }
@@ if (canAskLsp) { ... requestDefinition callback ... {
                         PopupItem item;
-                        item.label = ShortPathLabel(path);
+                        item.label = ShortPathLabel(path) + ":" +
+                                     std::to_string(static_cast<long long>(
+                                                        location.range.start.line) + 1);
                         item.kind = "lsp";
-                        item.detail = path;
+                        item.detail = QuickJumpPopup::CompactDetailPath(
+                            path, npide::path::PathToUtf8(workspaceRoot_), std::string());
                         item.file = PathFromUtf8(path);
                         item.position = Position{
```

说明：`position.line` 是 0 基（原代码 `openLocation(... line + 1)` 也 +1），故 label 行号同样 `+1`；`CompactDetailPath` 内部已做 UI 侧 42%/12 DIP/省略号防倒灌，不再依赖调用方裁剪长度。

## 5. 接线落地确认（lead 已应用）

- `src/ui/MainWindow.cpp:2402`（`onMouseWheel()` 首段）已按 §4.1 加入：
  `if (quickJump_.visible() && quickJump_.handleMouseWheel(point, delta)) { invalidateAll(); return; }`
  —— 弹窗范围内滚轮滚动候选列表且背景不随动；弹窗外返回 false 不影响既有面板/编辑器滚轮。
- `src/ui/MainWindowCommands.cpp` 已按 §4.2 应用三处：
  - `goToDefinition()` appendCandidate（L2088-L2098）：`item.label = ShortPathLabel(file) + ":" + ...`、`item.detail = QuickJumpPopup::CompactDetailPath(file, PathToUtf8(workspaceRoot_), container)`；
  - symbolIndex 调用点（L2101）：`appendCandidate(record.file, record.range.start, record.kind, record.container)`；
  - LSP 回调（L2140-L2147）：label 带 `:line`、detail 用 `CompactDetailPath(path, ..., std::string())`。
- 以上均在本报告 §3 的最终全绿 ctest 构建之内（构建/测试在此状态下完成）。

## 6. 未覆盖 / 风险

- 未做真实 GUI 截图（本工作包纯几何/模型断言；RAC-83 的实机截图由 lead 的 T4.4 截图矩阵覆盖）。
- `CompactDetailPath` 的 48 码点预算为视觉经验值；drawTextEllipsis 仍会按实际像素宽度二次截断，二者叠加不会越界。
- 构建辅助产物在 `build/quickjump/tucheck/`（仅构建目录内，不影响源码树）。
