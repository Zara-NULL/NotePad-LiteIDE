-- SPDX-License-Identifier: MIT
-- 故意包含语法错误的 Lua 样本（用于 AC-05 / FR-11 诊断与 Quick Fix 演示）
local M = {}

function M.broken(value)
    if value > 0 then
        print("positive")
    -- 缺少 end：Tree-sitter 应报告 MISSING/ERROR
    return value
end

function M.unclosed(
    print("missing close paren"
}

return M
