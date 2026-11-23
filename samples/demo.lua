-- SPDX-License-Identifier: MIT
-- 演示样本：Lua 5.4 语法（Tree-sitter 高亮/面包屑/语法诊断）。
local M = {}

--- 计算斐波那契数列
function M.fib(n)
    if n < 2 then
        return n
    end
    return M.fib(n - 1) + M.fib(n - 2)
end

function M:init(options)
    self.options = options or {}
    for i = 1, 10 do
        print(("fib(%d) = %d"):format(i, M.fib(i)))
    end
    return self
end

local t = { 1, 2, 3, nested = { a = "lua", b = true } }
for k, v in pairs(t) do
    print(k, v)
end

return M
