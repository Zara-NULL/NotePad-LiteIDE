# core-editor 工作包（task-54）— v1.4.2「十一次审查」整改报告

- 仓库：`D:\DSh workspace\NotePad-LiteIDE`，基线 `HEAD=3314903`（v1.4.1，启动时工作树干净）。
- 依据：`43-十一次审查-漏洞报告单.md` §2.2/§2.3、`44-十一次审查-修改意见.md` §2.2、`45-十一次审查-修改任务表.md` T2.1/T2.2/T3.1、`46-十一次审查-修改需求单.md` BR-98/BR-100、SR-28、RAC-88/RAC-90。
- 交付：T2.1（P1）LSP 重启动窗代次竞态；T2.2（P1）`/LIBPATH:` 迁移与 `/link` 大小写；T3.1（P2）编辑器纯插入 Undo 折叠错锚、空占位符 Snippet Tab、QuickJumpPopup 代理对/中文 IME。

## 0. 缺陷核实结论（HEAD 3314903 原始行号，全部真实存在）

| 缺陷 | 结论 | 证据（修复前） |
| --- | --- | --- |
| `LSP-R11-01` `start()` `stopping`/`generation` 窗口竞态 | **真实存在** | `src/intelligence/LspClient.cpp:616` `impl_->stopping.store(false)`；`:651-652` 才 `generation.fetch_add(1)`（35 行窗口）。`stop()`（`:766-767`）只置 `stopping=true`、**不递增** generation；`onExit`（`:544-545`）只查 `stopping`，**忽略 `result.cancelled`**。旧进程滞后 onExit 落在 `stopping=false → generation++` 窗口内时，代次比较仍相等 → 被当成本代新进程崩溃：`crashTimes` 虚增、可能直接 `Failed`/`CircuitOpen`。 |
| `BUILD-R11-01` `/libpath:` 死代码阴影 + `/link` 大小写遗漏 | **真实存在** | `src/core/Settings.cpp:438` 只列 `/link`/`/LINK`/`/Link`/`-link` 四种字面；`:444` `lowered.rfind("/link",0)==0 || lowered.rfind("/libpath:",0)==0` 提前把 `/LIBPATH:` 塞进 `extraLinkFlags`，令 `:469-472` 的 `libraryDirs` 分支成为死代码；`/lInK` 等混合大小写被 `:444` 前缀命中后误存为 link flag。 |
| `EDIT-R11-01` 纯插入 Undo/Redo 折叠首行第 0 列错锚 | **真实存在，但错锚点位于视图映射层** | v1.4.1（R10/BR-90）`TextDocument::undo/redo` 已通过 `ComputeRestoreRange`/`FillRestoreLineRange` 报告精确恢复范围（`src/editor/TextDocument.cpp:685-745`、`:183-197`），故报告所引 `TextDocument.cpp#L188-L195` 的 `lastRestoredLine = firstRestoredLine`（纯插入 removedLength==0 时）只是“范围语义”未加标志；真正的错锚在 `src/ui/EditorViewport.cpp:2137-2160` 的 exactRestore 映射：纯插入时把 `oldStart == editLine` 当成“被擦除行”折叠回 `editLine`，而第 0 列插入会把旧行整体下移，折叠应随之下移 `lineDelta`。已在 `compensateFoldsForChange()` 修复（TextDocument 无需再改）。 |
| `EDIT-R11-01` 空占位符 Snippet 首 Tab 退出 | **真实存在** | `src/ui/EditorViewport.cpp:3281-3292`（修复前）`haveLiveSlot` 判定：所有槽位 `end==start`（`foo($1, $2)$0` 无默认文本，全部 `[pos,pos)`）→ 直接 `endSnippetSession()`，首个 Tab 即终止会话，`$2/$0` 不可达。 |
| `UI-R11-01` QuickJumpPopup 缺代理对缓冲 | **真实存在** | `src/ui/QuickJumpPopup.cpp:544-557`（修复前）`handleChar` 对单个 `wchar_t` 直接 `AppendUtf8(static_cast<char32_t>(character))`：代理对高/低半被各自编码成非法 3 字节“surrogate”UTF-8，过滤器无法与真实候选匹配，Backspace 也会切在坏序列上。中文（BMP）本身可输入，但 IME 组合文本无路由。 |
| `UI-R11-01` QuickJump IME 未路由 | **真实存在（MainWindow 侧）** | `src/ui/MainWindow.cpp:1402-1428` `onImeComposition()` 仅 `AgentPanel` 聚焦分支 + 编辑器 `imeBridge_`/`insertTextAtCaret`；`quickJump_.visible()` 时组合结果直接进编辑器，QuickJump 过滤器收不到中文。按硬性要求只给出精确补丁，未改 MainWindow.*。 |

## 1. 改动清单（严格写作用域内）

### T2.1 `src/intelligence/LspClient.{hpp,cpp}`
- 新增纯逻辑守卫 `npide::lsp::ProcessGeneration`（`ProcessGeneration.hpp` 即 `LspClient.hpp` 内联实现）：
  - `begin()`：**先** `generation.fetch_add(1)`，**后** `stopping.store(false)` —— 消除 35 行窗口；
  - `retire()`：`stop()` 先递增代次再置 `stopping`，排队中的旧回调直接判 `Stale`；
  - `classifyExit(callbackGeneration, cancelled)` → `Stale / Stopped / Crashed`：代次不符=忽略；`cancelled` 或 `stopping`=正常停止；否则=崩溃。
- `Impl` 用 `lsp::ProcessGeneration generations;` 取代原 `std::atomic<bool> stopping` + `std::atomic<uint64_t> generation`。
- `start()` 在 `impl_->config = config;` 之后立即 `generations.begin()`（取代原 `stopping.store(false)`），ProcessRunner 的 output/exit 回调统一用 `generations.current()` / `classifyExit()`；`onExit(result, deliberateStop)` 增加 `result.cancelled` 守卫。
- `stop()` 首行 `impl_->generations.retire();`。
- 依赖：`impl_->job` 存在时 `start()` 内部的 `stop()` 也会先 retire，再 begin 分配新代次，旧代次回调不可能误命中。

### T2.2 `src/core/Settings.cpp`（仅 `AppendLegacyFlag()` 区域）
- 删除 `|| lowered.rfind("/libpath:", 0) == 0`（原 L444），`/LIBPATH:` 重新落到 `str::StartsWithI(token, "/LIBPATH:")` → `preset->libraryDirs`。
- `/link` 改为大小写不敏感**严格**匹配：`str::EqualsI(token,"/link") || str::EqualsI(token,"-link")` 直接忽略（`/lInK`、`/LiNk` 等不再误存）；真正 `/link...` 前缀噪音仍只进 `extraLinkFlags`。
- 其它编译/链接字段顺序与去重逻辑未动。

### T3.1 `src/ui/EditorViewport.cpp`
- `compensateFoldsForChange()` exactRestore 分支：当 `change.removedLength == 0 && shift > 0`（纯插入恢复）时按插入列的列号区分——
  - 行首（`positionAt(change.offset).column == 0`）：`first = editLine, last = editLine - 1`，即所有 `oldStart >= editLine` 的折叠统一下移 `shift`；
  - 行中插入：`first = editLine + 1, last = editLine`，折叠首行保持原行号、仅折叠体按净增量增长。
  - 修复工具：真正的纯插入没有“被擦除行”，不再把 `oldStart == editLine` 折叠回新插入行。
- `handleKeyDown(VK_TAB)`：删除 `haveLiveSlot` 提前结束逻辑；`snippet_.next < slots.size()` 时即使槽位为 `[pos,pos)` 也合法跳转；无下一槽时仍走 `$0` 收尾；“整段插入被撤销”的 ghost session 继续由 `endSnippetIfInsertionReverted()`（`onDocumentChanged` 路径）关闭。

### T3.1 `src/ui/QuickJumpPopup.{hpp,cpp}`
- `handleChar()`：新增 UTF-16 高/低代理对缓冲（`wchar_t pendingHighSurrogate_`），高半先缓存、低半合成 `U+10000+`，`AppendUtf8` 合法标量；孤立低半丢弃、BMP 字符打断未完成高半；Backspace 清除 pending。
- 新增 `bool handleImeText(std::wstring_view text)`：IME `GCS_RESULTSTR` 的 UTF-16 串逐单元走同一缓冲（emoji/CJK 扩展 B 不拆半）。
- `show()/hide()` 重置代理对缓冲。
- 过滤匹配 `ItemMatchesFilter` 已同时匹配 `label`+`detail`，中文查询按 UTF-8 字节有序子序列命中（新增中文 label/detail 用例固化）。

### MainWindow IME 补丁（**未改文件**，已 send_message 给 lead）
`MainWindow::onImeComposition()` 在 AgentPanel 分支之后、`imeBridge_.onComposition(...)` 之前插入 `if (quickJump_.visible()) { ... GCS_RESULTSTR → quickJump_.handleImeText(text); ... return; }`；`GCS_COMPSTR` 仅消费不提交（避免拼音页重复追加）。精确 diff 见消息记录与第 5 节。

## 2. 新增/更新测试

| 文件 | 用例 | 断言数 |
| --- | --- | --- |
| `tests/unit/intel_lsp_transport.cpp` | `500 LspClient stop/start cycles drop late child exits (LSP-R11-01)`：500 × (start→stop→start) 注入滞后 onExit，断言 Stale 丢弃、当前代真实崩溃仍判 Crashed、取消判 Stopped、代次单调（末态 1999/2000）；既有 stale-exit 用例补 `crashCount()==0 && !circuitOpen()` | 6002（`[r11]`） |
| `tests/unit/core_build_preset_test.cpp` | `Legacy /LIBPATH and mixed-case /link migrate once into libraryDirs`：`/LIBPATH:"C:\lib"`、`/LIBPATH:"D:\a b"` → `libraryDirs`；`/link`,`/LINK`,`/Link`,`/lInK` 全字段零残留；重复迁移不重复；原 `-L/-l` 用例断言改为 `libraryDirs` | 29（`[r11]` 2 cases） |
| `tests/ui/ui_fold_model_test.cpp` | `Redo of a column-0 pure insertion keeps a fold on the moved header`：40 行文档 3 个折叠，折叠首行第 0 列插 2 行 → 折叠 5/15/25→7/17/27，undo→回原行，redo→再下移；行中插入首行不动；文档首纯插入整体下移 | 68（`[r11]` 共 3 cases，含 snippet 2 cases） |
| `tests/ui/ui_snippet_session_test.cpp` | `Empty placeholders in foo($1, $2)$0 advance on every Tab`（$1→Tab→$2→输入 x→Tab→$0，3 槽全经历）；`Undoing foo($1, $2)$0 closes the session before the next Tab`（整段撤销后 ghost session 关闭） | 同上 |
| `tests/ui/quickjump_layout_test.cpp` | `[ui-r11-01]` 3 用例：emoji U+1F600（D83D DE00）与 CJK Ext-B U+20000（D840 DC00）代理对合成合法 UTF-8、孤立低半丢弃、Backspace 整码点删；`handleImeText` 提交“中文😀”、隐藏态忽略；中文 label/detail 过滤 + IME 端到端选中 | 38 |

## 3. 真实构建/测试（build/coreeditor，Debug，`--parallel 2`，一次一个 target）

```bash
cmake -S . -B build/coreeditor -G "Visual Studio 18 2026" -A x64 \
  -DNPIDE_BUILD_TESTS=ON -DNPIDE_GRAMMAR_P1=ON -DNPIDE_GRAMMAR_COMPRESS=ON \
  -DCMAKE_CONFIGURATION_TYPES=Debug -DNPIDE_PYTHON="<python>"
cmake --build build/coreeditor --config Debug --parallel 2 --target npide_test_intel   # EXIT=0
cmake --build build/coreeditor --config Debug --parallel 2 --target npide_test_core    # EXIT=0
cmake --build build/coreeditor --config Debug --parallel 2 --target npide_test_ui      # EXIT=0
```

定向运行（本工作包改动）：
```
npide_test_intel.exe "[r11]"      -> All tests passed (6002 assertions in 1 test case)
npide_test_core.exe  "[r11]"      -> All tests passed (29 assertions in 2 test cases)
npide_test_ui.exe    "[r11]"      -> All tests passed (68 assertions in 3 test cases)
npide_test_ui.exe    "[ui-r11-01]"-> All tests passed (38 assertions in 3 test cases)
```

真实 ctest（首次全量）摘要：

```
1/3 Test #1: npide_test_core  ..................   Passed   15.61 sec
2/3 Test #4: npide_test_intel .................   Passed   22.92 sec
3/3 Test #8: npide_test_ui ....................***Failed    7.46 sec

67% tests passed, 1 tests failed out of 3
Total Test time (real) =  46.03 sec
```

`npide_test_ui` 的 4 个失败用例全部位于 `tests/ui/ui_build_preset_management_test.cpp`（ToolchainDialog 字段菜单/表格行测试，属 task-53 `toolchain-menu` 在途改动：L987-990、L1036-1037、L1100-1103、L1132/L1137），与本工作包文件无关；本工作包相关的 `[r11]`/`[ui-r11-01]` 用例全绿。收尾 ctest 结果见第 4 节（待 toolchain-menu 收口后重跑）。

## 4. 收尾复跑（build/coreeditor，Debug）

首次全量 ctest 中 `npide_test_ui` 的 4 个失败用例全部位于 `tests/ui/ui_build_preset_management_test.cpp`（ToolchainDialog 字段菜单/表格行测试，属 task-53 `toolchain-menu` 在途改动：L987-990、L1036-1037、L1100-1103、L1132/L1137），与本工作包文件无关。已向 toolchain-menu 同步“我构建时读到其较早测试文件”；在其 19:30 更新 `ToolchainDialog.*` / `ui_build_preset_management_test.cpp` 后重建 `npide_test_ui` 并复跑：

```
Test project D:/DSh workspace/NotePad-LiteIDE/build/coreeditor
    Start 1: npide_test_core
1/3 Test #1: npide_test_core ..................   Passed   14.21 sec
    Start 4: npide_test_intel
2/3 Test #4: npide_test_intel .................   Passed   21.78 sec
    Start 8: npide_test_ui
3/3 Test #8: npide_test_ui ....................   Passed    7.75 sec

100% tests passed, 0 tests failed out of 3
Total Test time (real) =  43.74 sec
```

结论：**npide_test_intel / npide_test_core / npide_test_ui 三个 target 真实 ctest 全绿（3/3，100% PASS）**，本工作包 `[r11]` / `[ui-r11-01]` 用例全部通过。

## 5. MainWindow IME 精确补丁

锚点：`src/ui/MainWindow.cpp` `MainWindow::onImeComposition()`，AgentPanel `panelFocus` 分支结束 `}`（HEAD L1428）之后、`imeBridge_.onComposition(wParam, lParam);`（L1429）之前：

```diff
@@ -1425,6 +1425,28 @@ void MainWindow::onImeComposition(WPARAM wParam, LPARAM lParam) {
         ::ImmReleaseContext(hwnd_, context);
         invalidateAll();
         return;
     }
+    // T3.1 / UI-R11-01 / BR-100 / RAC-90: while the quick-jump popup is visible
+    // it owns the keyboard (see onChar), so an IME-composed CJK/emoji string must
+    // reach its filter instead of the editor. GCS_RESULTSTR is the committed
+    // text: hand the UTF-16 units to QuickJumpPopup::handleImeText(), which
+    // buffers surrogate pairs and appends valid UTF-8. GCS_COMPSTR is the
+    // in-flight preedit: consume it so pinyin never leaks into the editor, but
+    // do not commit it (every pinyin page would otherwise be appended).
+    if (quickJump_.visible()) {
+        const HIMC context = ::ImmGetContext(hwnd_);
+        if (context == nullptr) return;
+        if ((lParam & GCS_RESULTSTR) != 0) {
+            const LONG bytes =
+                ::ImmGetCompositionStringW(context, GCS_RESULTSTR, nullptr, 0);
+            if (bytes > 0) {
+                std::wstring text(static_cast<std::size_t>(bytes) / sizeof(wchar_t), L'\0');
+                ::ImmGetCompositionStringW(context, GCS_RESULTSTR, text.data(), bytes);
+                quickJump_.handleImeText(text);
+            }
+        }
+        ::ImmReleaseContext(hwnd_, context);
+        invalidateAll();
+        return;
+    }
     imeBridge_.onComposition(wParam, lParam);
     const HIMC context = ::ImmGetContext(hwnd_);
```

## 6. 未覆盖 / 风险 / 说明

1. **TextDocument 未改**：核实后 v1.4.1 已由 R10/BR-90 输出精确恢复范围，R11 的残余错锚在 `EditorViewport::compensateFoldsForChange()`（已在允许作用域内修复），故未对 `TextDocument.{hpp,cpp}` 做多余改动；报告中如实记录该定位偏差。
2. **ASan 未跑**：T2.1 压测为纯逻辑 500 轮（任务允许“纯逻辑/ASan”二选一），构建为 Debug 配置；ASan 三配置门禁属 T3.3（lead）。
3. **COMPSTR 语义**：QuickJump 过滤仅提交 `GCS_RESULTSTR`，`GCS_COMPSTR` 只消费不提交；如需拼音 preedit 实时预览（显示未上屏文本）需 QuickJump 增加 preview 字段，可另行追加。
4. **构建竞争**：期间 `src/core/Settings.cpp` 因 task-52 的 `AcpProfileSettings::*` 定义误入匿名 namespace 短暂编译失败（C2888），已由 agent-acp 修复；本工作包最终构建不自带该问题。
5. 未改 `MainWindow.*`、`ToolchainDialog/SettingsTab`、`AgentPanel/Acp*`、`LanguageId.cpp`、CMake、版本号；未 git commit/checkout/reset。
