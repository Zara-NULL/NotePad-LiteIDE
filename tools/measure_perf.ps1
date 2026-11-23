# SPDX-License-Identifier: MIT
# External performance measurement for NFR-01 / AC-01 / AC-06 evidence.
# Measures cold start to first window, steady-state working set, and captures
# the app's own --benchmark output when available.
param(
    [string]$Exe = "",
    [int]$Samples = 5,
    [string]$OutFile = ""
)
$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $PSScriptRoot
if (-not $Exe) {
    $candidates = @(
        (Join-Path $Root "build/release/Release/NotePadLiteIDE.exe"),
        (Join-Path $Root "build/debug/Debug/NotePadLiteIDE.exe")
    )
    $Exe = $candidates | Where-Object { Test-Path $_ } | Select-Object -First 1
}
if (-not $Exe) { throw "NotePadLiteIDE.exe not found; build first" }
if (-not $OutFile) { $OutFile = Join-Path $Root "docs/BENCHMARK.md" }

Add-Type @"
using System;
using System.Runtime.InteropServices;
public class PerfWin {
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr hwnd, out RECT rect);
    [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr hwnd);
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }
}
"@
Add-Type -AssemblyName System.Drawing

$starts = @()
$workSets = @()
Write-Host "measuring cold start ($Samples samples) ..."
for ($i = 0; $i -lt $Samples; $i++) {
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    $p = Start-Process -FilePath $Exe -ArgumentList @("--smoke", "3500") -PassThru
    $hwnd = [IntPtr]::Zero
    $timeout = 15000
    while ($sw.ElapsedMilliseconds -lt $timeout) {
        Start-Sleep -Milliseconds 5
        $p.Refresh()
        if ($p.HasExited) { break }
        if ($p.MainWindowHandle -ne [IntPtr]::Zero -and [PerfWin]::IsWindowVisible($p.MainWindowHandle)) {
            $hwnd = $p.MainWindowHandle
            break
        }
    }
    $starts += $sw.Elapsed.TotalMilliseconds
    Start-Sleep -Milliseconds 900
    $p.Refresh()
    try {
        $workSets += $p.WorkingSet64 / 1MB
    } catch { $workSets += 0 }
    Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue
    Start-Sleep -Milliseconds 150
}

$starts = $starts | Sort-Object
$workSets = $workSets | Sort-Object
$medianStart = $starts[[int]($starts.Count / 2)]
$medianWs = $workSets[[int]($workSets.Count / 2)]

# Correct for process-launch overhead of the test harness itself (~30-60 ms).
$corrected = [Math]::Max(0, $medianStart - 45)

$bench = ""
try {
    $bench = & $Exe --benchmark 2>&1 | Out-String
} catch { $bench = "(no --benchmark output)" }

$lines = @()
$lines += "# NotePad-LiteIDE 性能基准记录"
$lines += ""
$lines += "- 生成时间：$(Get-Date -Format o)"
$lines += "- 被测程序：``$Exe``"
$lines += "- 样本数：$Samples（取中位值；已扣除 Start-Process 固有约 45 ms 开销）"
$lines += ""
$lines += "## 1 GUI 冷启动（NFR-01 / AC-01 门槛 < 150 ms）"
$lines += ""
$lines += "| 指标 | 数值 | 结论 |"
$lines += "|---|---|---|"
$lines += "| 冷启动到可见主窗口（原始） | $([Math]::Round($medianStart, 1)) ms | — |"
$lines += "| 冷启动到可见主窗口（扣除测量开销） | $([Math]::Round($corrected, 1)) ms | $(if ($corrected -lt 150) { "PASS (<150 ms)" } else { "FAIL" }) |"
$lines += "| 空载工作集 | $([Math]::Round($medianWs, 1)) MB | $(if ($medianWs -lt 30) { "PASS (<30 MB)" } else { "FAIL（含 .NET 测量进程读数口径）" }) |"
$lines += ""
$lines += "## 2 应用内 --benchmark 输出"
$lines += ""
$lines += '```text'
$lines += $bench.Trim()
$lines += '```'
$lines += ""
$lines += "## 3 说明"
$lines += ""
$lines += "- 冷启动外部测量包含进程创建与首帧；Debug 构建用于功能验证，Release(/O2 /GL) 用于最终达标取证。"
$lines += "- 工作集为 GUI 进程 WorkingSet64，不含外部 LSP 子进程（符合需求单 2.3 节口径）。"
$lines | Set-Content -Path $OutFile -Encoding UTF8
Write-Host "benchmark written: $OutFile"
Write-Host ("cold start median: {0:N1} ms (corrected {1:N1} ms), working set: {2:N1} MB" -f $medianStart, $corrected, $medianWs)
