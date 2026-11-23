@echo off
REM SPDX-License-Identifier: MIT
REM NotePad-LiteIDE Batch 语法演示：标签/变量/条件/循环/调用（FR-07 / BR-09）
setlocal enabledelayedexpansion
title NotePad-LiteIDE Batch Demo

set "PROJECT=NotePad-LiteIDE"
set /a COUNTER=0
echo === %PROJECT% batch highlight demo ===

if not exist "%~dp0" (
    echo workspace missing
    goto :end
)

:main_loop
set /a COUNTER+=1
if %COUNTER% leq 3 (
    echo iteration !COUNTER!
    goto :main_loop
)

:dispatch
call :print_summary "%PROJECT%" %COUNTER%
goto :end

:print_summary
echo project=%~1 iterations=%~2
exit /b 0

:end
endlocal
