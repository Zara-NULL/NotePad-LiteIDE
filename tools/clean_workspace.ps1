# SPDX-License-Identifier: MIT
# Workspace hygiene: removes build trees, intermediate logs, download caches and
# test fixture residue so a clean source tree can be archived (DEV-05 / BR-11).
# ASCII only so any Windows PowerShell code page parses it.
param(
    [switch]$KeepBuild,
    [switch]$KeepCache,
    [switch]$DryRun
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $PSScriptRoot
Set-Location $Root

$targets = @()
if (-not $KeepBuild) {
    $targets += Get-ChildItem -Directory -Path $Root -Filter "build*" -ErrorAction SilentlyContinue
}
$targets += Get-Item (Join-Path $Root "_logs") -ErrorAction SilentlyContinue
if (-not $KeepCache) {
    $targets += Get-Item (Join-Path $Root "_cache") -ErrorAction SilentlyContinue
}
# Test fixture residue that must never be part of the delivered tree.
foreach ($name in @("lua_project", "project", "rust_project", "_bench_tmp", "userdata")) {
    $item = Get-Item (Join-Path $Root $name) -ErrorAction SilentlyContinue
    if ($item) { $targets += $item }
}

$freed = 0
foreach ($item in $targets) {
    $size = 0
    if ($item.PSIsContainer) {
        $size = (Get-ChildItem $item.FullName -Recurse -File -ErrorAction SilentlyContinue |
                 Measure-Object -Property Length -Sum).Sum
    } else {
        $size = $item.Length
    }
    if (-not $size) { $size = 0 }
    $freed += $size
    if ($DryRun) {
        Write-Host ("[dry-run] would remove {0} ({1:N1} MB)" -f $item.FullName, ($size / 1MB))
    } else {
        Write-Host ("removing {0} ({1:N1} MB)" -f $item.FullName, ($size / 1MB))
        Remove-Item $item.FullName -Recurse -Force -ErrorAction SilentlyContinue
    }
}

Write-Host ""
Write-Host ("cleanup complete: {0} entries, {1:N1} MB reclaimed" -f $targets.Count, ($freed / 1MB))
Write-Host "note: 'dist/' release artifacts and 'third_party/' vendored sources are intentionally kept"
