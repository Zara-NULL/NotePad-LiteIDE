# SPDX-License-Identifier: MIT
# UI smoke acceptance helper (owned by the UI+app module).
# 1. Compiles the UI object target and (optionally) the full executable.
# 2. Launches NotePadLiteIDE.exe --smoke <ms> with an optional file/folder.
# 3. Waits for the window, captures a PNG screenshot, checks the exit code is 0.
#
# Usage examples:
#   pwsh -File tools/ui_smoke.ps1
#   pwsh -File tools/ui_smoke.ps1 -SkipBuild -OpenFile "D:\proj\src\main.cpp"
param(
    [string]$Exe = "",
    [string]$OutFile = "",
    [string]$OpenFile = "",
    [int]$SmokeMs = 3000,
    [switch]$SkipBuild,
    [switch]$BuildOnly
)
$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $PSScriptRoot
$BuildDir = Join-Path $Root "build/ui"
# v1.4.1 (CLEAN-R10-01): resolve CMake from the environment instead of a
# hard-coded personal Visual Studio path.
if ($env:NPIDE_CMAKE_DIR -and (Test-Path -LiteralPath $env:NPIDE_CMAKE_DIR)) {
    $env:PATH = "$env:NPIDE_CMAKE_DIR;$env:PATH"
} else {
    $cmakeOnPath = Get-Command cmake.exe -ErrorAction SilentlyContinue
    if (-not $cmakeOnPath) {
        $vsCmake = @()
        if ($env:VSINSTALLDIR) {
            $vsCmake += (Join-Path $env:VSINSTALLDIR "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin")
        }
        if (${env:ProgramFiles}) {
            $vsCmake += (Join-Path ${env:ProgramFiles} "Microsoft Visual Studio\2022\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin")
            $vsCmake += (Join-Path ${env:ProgramFiles} "Microsoft Visual Studio\2022\Professional\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin")
        }
        foreach ($candidate in $vsCmake) {
            if ($candidate -and (Test-Path -LiteralPath (Join-Path $candidate "cmake.exe"))) {
                $env:PATH = "$candidate;$env:PATH"
                break
            }
        }
    }
}

if (-not $SkipBuild) {
    Write-Host "[ui_smoke] configuring build/ui ..."
    cmake -S $Root -B $BuildDir -G "Visual Studio 18 2026" -A x64 -DNPIDE_BUILD_TESTS=ON | Out-Null
    Write-Host "[ui_smoke] building npide_ui_obj ..."
    cmake --build $BuildDir --config Debug --target npide_ui_obj | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "npide_ui_obj build failed" }
    Write-Host "[ui_smoke] building NotePadLiteIDE.exe ..."
    cmake --build $BuildDir --config Debug --target NotePadLiteIDE | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "NotePadLiteIDE build failed (dependency modules may still be in progress)" }
    if ($BuildOnly) { Write-Host "[ui_smoke] build-only mode: OK"; exit 0 }
}

if (-not $Exe) {
    $Exe = Join-Path $BuildDir "Debug/NotePadLiteIDE.exe"
}
if (-not (Test-Path $Exe)) { throw "executable not found: $Exe" }
if (-not $OutFile) {
    $OutFile = Join-Path $Root ("docs/screenshots/ui-smoke-{0}.png" -f (Get-Date -Format yyyyMMdd-HHmmss))
}
New-Item -ItemType Directory -Path (Split-Path -Parent $OutFile) -Force | Out-Null

Add-Type -AssemblyName System.Drawing
Add-Type @"
using System;
using System.Runtime.InteropServices;
public class UiSmokeCapture {
    [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr hwnd, IntPtr hdc, uint flags);
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr hwnd, out RECT rect);
    [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr hwnd);
    [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
    [DllImport("user32.dll")] public static extern bool SetProcessDpiAwarenessContext(IntPtr value);
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }
}
"@
try { [UiSmokeCapture]::SetProcessDpiAwarenessContext([IntPtr](-4)) | Out-Null } catch { [UiSmokeCapture]::SetProcessDPIAware() | Out-Null }

$launchArgs = @("--smoke", "$SmokeMs")
if ($OpenFile) {
    # Quote explicitly: Start-Process joins ArgumentList without quoting, which
    # would split paths containing spaces (the app must not see split args).
    $launchArgs += ('"' + $OpenFile + '"')
}
Write-Host "[ui_smoke] launching: $Exe $($launchArgs -join ' ')"
$proc = Start-Process -FilePath $Exe -ArgumentList $launchArgs -PassThru
Start-Sleep -Milliseconds 1200
$proc.Refresh()
$hwnd = $proc.MainWindowHandle
if ($hwnd -eq [IntPtr]::Zero) {
    Start-Sleep -Milliseconds 1500
    $proc.Refresh()
    $hwnd = $proc.MainWindowHandle
}
if ($hwnd -ne [IntPtr]::Zero) {
    [UiSmokeCapture]::SetForegroundWindow($hwnd) | Out-Null
    Start-Sleep -Milliseconds 350
    $rect = New-Object UiSmokeCapture+RECT
    [UiSmokeCapture]::GetWindowRect($hwnd, [ref]$rect) | Out-Null
    $w = $rect.Right - $rect.Left
    $h = $rect.Bottom - $rect.Top
    if ($w -gt 0 -and $h -gt 0) {
        $bmp = New-Object System.Drawing.Bitmap $w, $h
        $graphics = [System.Drawing.Graphics]::FromImage($bmp)
        $hdc = $graphics.GetHdc()
        [UiSmokeCapture]::PrintWindow($hwnd, $hdc, 2) | Out-Null
        $graphics.ReleaseHdc($hdc)
        $graphics.Dispose()
        $bmp.Save($OutFile, [System.Drawing.Imaging.ImageFormat]::Png)
        $bmp.Dispose()
        Write-Host "[ui_smoke] screenshot: $OutFile"
    } else {
        Write-Warning "[ui_smoke] window rect empty; no screenshot"
    }
} else {
    Write-Warning "[ui_smoke] main window handle not found"
}
$exited = $proc.WaitForExit(($SmokeMs + 8000))
if (-not $exited) {
    Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue
    throw "[ui_smoke] process did not exit within smoke window"
}
$code = $proc.ExitCode
Write-Host "[ui_smoke] exit code: $code"
if ($code -ne 0) { throw "[ui_smoke] FAILED: non-zero exit code $code" }
Write-Host "[ui_smoke] PASS"
