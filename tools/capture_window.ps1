# SPDX-License-Identifier: MIT
# Launches NotePad-LiteIDE in smoke mode and captures its main window to PNG
# for visual acceptance evidence (AC-08 / W6.5).
param(
    [string]$Exe = "",
    [string]$OutFile = "",
    [string]$OpenFile = "",
    [int]$SmokeMs = 4000,
    [int]$DelayMs = 1500
)
$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $PSScriptRoot
if (-not $Exe) {
    $candidates = @(
        (Join-Path $Root "build/debug/Debug/NotePadLiteIDE.exe"),
        (Join-Path $Root "build/release/Release/NotePadLiteIDE.exe"),
        (Join-Path $Root "dist/NotePad-LiteIDE-1.0.0-standalone/NotePadLiteIDE.exe")
    )
    $Exe = $candidates | Where-Object { Test-Path $_ } | Select-Object -First 1
}
if (-not $Exe) { throw "NotePadLiteIDE.exe not found; build first" }
if (-not $OutFile) {
    $OutFile = Join-Path $Root "docs/screenshots/smoke-$(Get-Date -Format yyyyMMdd-HHmmss).png"
}
New-Item -ItemType Directory -Path (Split-Path -Parent $OutFile) -Force | Out-Null

Add-Type -AssemblyName System.Drawing
Add-Type @"
using System;
using System.Runtime.InteropServices;
public class WinCapture {
    [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr hwnd, IntPtr hdc, uint flags);
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr hwnd, out RECT rect);
    [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr hwnd);
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }
}
"@

# Build one properly quoted argument string: Start-Process -ArgumentList with an
# array does not quote paths containing spaces (would be split into fragments).
$argLine = "--smoke $SmokeMs"
if ($OpenFile) { $argLine += " `"$OpenFile`"" }
$proc = Start-Process -FilePath $Exe -ArgumentList $argLine -PassThru
Start-Sleep -Milliseconds $DelayMs
$proc.Refresh()
$hwnd = $proc.MainWindowHandle
if ($hwnd -eq [IntPtr]::Zero) {
    Write-Warning "no main window handle yet; waiting"
    Start-Sleep -Milliseconds 1500
    $proc.Refresh()
    $hwnd = $proc.MainWindowHandle
}
if ($hwnd -eq [IntPtr]::Zero) {
    Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue
    throw "application window never appeared"
}
[WinCapture]::SetForegroundWindow($hwnd) | Out-Null
Start-Sleep -Milliseconds 400
$rect = New-Object WinCapture+RECT
[WinCapture]::GetWindowRect($hwnd, [ref]$rect) | Out-Null
$w = $rect.Right - $rect.Left
$h = $rect.Bottom - $rect.Top
if ($w -le 0 -or $h -le 0) { $w = 1280; $h = 800 }
$bmp = New-Object System.Drawing.Bitmap $w, $h
$g = [System.Drawing.Graphics]::FromImage($bmp)
$hdc = $g.GetHdc()
$ok = [WinCapture]::PrintWindow($hwnd, $hdc, 2)
$g.ReleaseHdc($hdc)
$g.Dispose()
$bmp.Save($OutFile, [System.Drawing.Imaging.ImageFormat]::Png)
$bmp.Dispose()
Write-Host "screenshot saved: $OutFile (PrintWindow=$ok, ${w}x${h})"
Start-Sleep -Milliseconds 300
if (-not $proc.HasExited) { Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue }
