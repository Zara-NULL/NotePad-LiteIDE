# SPDX-License-Identifier: MIT
# One-shot cold-start + steady-state memory probe (ASCII only on purpose so
# Windows PowerShell 5.1 parses it regardless of code page).
param(
    [string]$Exe = "build/release/Release/NotePadLiteIDE.exe",
    [int]$SmokeMs = 5000,
    [int]$IdleMs = 2000,
    [switch]$Screenshot,
    [string]$ScreenshotPath = "docs/screenshots/release-startup.png"
)
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System;
using System.Runtime.InteropServices;
public class QWin {
    [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr hwnd, IntPtr hdc, uint flags);
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr hwnd, out RECT rect);
    [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr hwnd);
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }
}
"@
$p = Start-Process -FilePath $Exe -ArgumentList "--smoke $SmokeMs" -PassThru
$sw = [System.Diagnostics.Stopwatch]::StartNew()
$hwnd = [IntPtr]::Zero
while ($sw.ElapsedMilliseconds -lt 15000) {
    Start-Sleep -Milliseconds 5
    $p.Refresh()
    if ($p.HasExited) { break }
    if ($p.MainWindowHandle -ne [IntPtr]::Zero -and [QWin]::IsWindowVisible($p.MainWindowHandle)) {
        $hwnd = $p.MainWindowHandle
        break
    }
}
$windowMs = $sw.Elapsed.TotalMilliseconds
Start-Sleep -Milliseconds $IdleMs
$p.Refresh()
$wsMb = [Math]::Round($p.WorkingSet64 / 1MB, 1)
$privateMb = [Math]::Round($p.PrivateMemorySize64 / 1MB, 1)
Write-Host ("MEASURE window_ms={0} ws_mb={1} private_mb={2}" -f [Math]::Round($windowMs,1), $wsMb, $privateMb)

if ($Screenshot -and $hwnd -ne [IntPtr]::Zero) {
    $rect = New-Object QWin+RECT
    [QWin]::GetWindowRect($hwnd, [ref]$rect) | Out-Null
    $w = $rect.Right - $rect.Left
    $h = $rect.Bottom - $rect.Top
    if ($w -gt 0 -and $h -gt 0) {
        $bmp = New-Object System.Drawing.Bitmap $w, $h
        $g = [System.Drawing.Graphics]::FromImage($bmp)
        $hdc = $g.GetHdc()
        $ok = [QWin]::PrintWindow($hwnd, $hdc, 2)
        $g.ReleaseHdc($hdc)
        $g.Dispose()
        $dir = Split-Path -Parent $ScreenshotPath
        if ($dir -and -not (Test-Path $dir)) { New-Item -ItemType Directory -Path $dir -Force | Out-Null }
        $bmp.Save($ScreenshotPath, [System.Drawing.Imaging.ImageFormat]::Png)
        $bmp.Dispose()
        Write-Host ("SCREENSHOT {0} printwindow={1} {2}x{3}" -f $ScreenshotPath, $ok, $w, $h)
    }
}
$deadline = (Get-Date).AddSeconds(25)
while (-not $p.HasExited -and (Get-Date) -lt $deadline) {
    Start-Sleep -Milliseconds 200
    $p.Refresh()
}
if (-not $p.HasExited) { Stop-Process -Id $p.Id -Force }
Write-Host ("EXITCODE {0}" -f $p.ExitCode)
