# SPDX-License-Identifier: MIT
# Measures the effect of an idle working-set trim (EmptyWorkingSet) on the app.
# Used to validate the NFR-01 memory strategy (RAC-11).
param(
    [string]$Exe = "build/release/Release/NotePadLiteIDE.exe",
    [int]$SmokeMs = 8000,
    [int]$IdleMs = 2500
)
$ErrorActionPreference = "Stop"
Add-Type @"
using System;
using System.Runtime.InteropServices;
public class WsTrim {
    [DllImport("kernel32.dll")] public static extern IntPtr OpenProcess(uint access, bool inherit, int pid);
    [DllImport("psapi.dll")] public static extern bool EmptyWorkingSet(IntPtr process);
    [DllImport("kernel32.dll")] public static extern bool CloseHandle(IntPtr handle);
}
"@
$p = Start-Process -FilePath $Exe -ArgumentList "--smoke $SmokeMs" -PassThru
Start-Sleep -Milliseconds $IdleMs
$p.Refresh()
$before = [Math]::Round($p.WorkingSet64 / 1MB, 1)
$h = [WsTrim]::OpenProcess(0x0100 -bor 0x0400, $false, $p.Id)  # PROCESS_SET_QUOTA|PROCESS_QUERY_INFORMATION
$trimmed = [WsTrim]::EmptyWorkingSet($h)
[WsTrim]::CloseHandle($h) | Out-Null
Start-Sleep -Milliseconds 400
$p.Refresh()
$after = [Math]::Round($p.WorkingSet64 / 1MB, 1)
Write-Host ("WS before_trim={0} MB after_trim={1} MB trimmed={2}" -f $before, $after, $trimmed)
try { $p.WaitForExit(6000) | Out-Null } catch {}
if (-not $p.HasExited) { Stop-Process -Id $p.Id -Force }
Write-Host ("EXITCODE {0}" -f $p.ExitCode)
