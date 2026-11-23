# SPDX-License-Identifier: MIT
# Release packaging: strict single-.exe build + portable green package (Q-05).
# Produces dist/ with SHA256SUMS.txt, PE hardening report and SBOM copy.
param(
    [string]$Configuration = "Release",
    [switch]$SkipBuild
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $PSScriptRoot
$CMakeDir = "D:\VS2026\VS2026\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin"
$Cmake = Join-Path $CMakeDir "cmake.exe"
$Env:PATH = "$CMakeDir;$env:PATH"
Set-Location $Root

$BuildDir = Join-Path $Root "build/release"
if (-not $SkipBuild) {
    & $Cmake --preset windows-x64-release
    if ($LASTEXITCODE -ne 0) { throw "configure failed" }
    & $Cmake --build $BuildDir --config $Configuration --parallel
    if ($LASTEXITCODE -ne 0) { throw "build failed" }
}

$Exe = Join-Path $BuildDir "$Configuration/NotePadLiteIDE.exe"
if (-not (Test-Path $Exe)) { throw "missing $Exe" }

$Version = "1.0.0"
$Dist = Join-Path $Root "dist"
if (Test-Path $Dist) { Remove-Item $Dist -Recurse -Force }
$Standalone = Join-Path $Dist "NotePad-LiteIDE-$Version-standalone"
$Portable = Join-Path $Dist "NotePad-LiteIDE-$Version-portable"
New-Item -ItemType Directory -Path $Standalone, $Portable | Out-Null

Copy-Item $Exe (Join-Path $Standalone "NotePadLiteIDE.exe")

Copy-Item $Exe (Join-Path $Portable "NotePadLiteIDE.exe")
New-Item -ItemType File -Path (Join-Path $Portable "portable.flag") | Out-Null
Copy-Item (Join-Path $Root "resources/themes") (Join-Path $Portable "themes") -Recurse -Force
Copy-Item (Join-Path $Root "README.md") $Portable -Force -ErrorAction SilentlyContinue
Copy-Item (Join-Path $Root "docs/SBOM.md") $Portable -Force -ErrorAction SilentlyContinue

# --- PE hardening audit (NFR-05 / W7.1 / SV-14) --------------------------
$Dumpbin = Get-ChildItem "D:\VS2026\VS2026\VC\Tools\MSVC\*\bin\Hostx64\x64\dumpbin.exe" |
    Sort-Object FullName -Descending | Select-Object -First 1
$audit = @()
$audit += "PE hardening audit for NotePadLiteIDE.exe ($Configuration)"
$audit += "generated: $(Get-Date -Format o)"
if ($Dumpbin) {
    $headers = & $Dumpbin.FullName /headers $Exe 2>&1 | Out-String
    $audit += ""
    $audit += "== Dynamic base / ASLR / DEP / CFG / GS =="
    $audit += ($headers -split "`n" | Select-String -Pattern "Dynamic base|NX compatible|Guard|High Entropy|Control Flow Guard" | ForEach-Object { $_.Line.Trim() })
    $deps = & $Dumpbin.FullName /dependents $Exe 2>&1 | Out-String
    $audit += ""
    $audit += "== Non-system dependencies (must be empty: /MT static CRT) =="
    $audit += ($deps -split "`n" | Select-String -Pattern "\.dll" | ForEach-Object { $_.Line.Trim() })
} else {
    $audit += "dumpbin.exe not found - audit skipped"
}
$vi = (Get-Item $Exe).VersionInfo
$audit += ""
$audit += "== VERSIONINFO (no process launch) =="
$audit += "FileVersion     : $($vi.FileVersion)"
$audit += "ProductVersion  : $($vi.ProductVersion)"
$audit += "CompanyName     : $($vi.CompanyName)"
$audit += "FileDescription : $($vi.FileDescription)"
$audit += "LegalCopyright  : $($vi.LegalCopyright)"
$audit += "OriginalFilename: $($vi.OriginalFilename)"
try {
    $sig = Get-AuthenticodeSignature $Exe
    $audit += "Authenticode    : $($sig.Status) ($($sig.SignerCertificate.Subject))"
} catch { $audit += "Authenticode    : unavailable" }
$audit | Set-Content -Path (Join-Path $Dist "PE-HARDENING-REPORT.txt") -Encoding UTF8

# --- hashes + archives ---------------------------------------------------
$hashes = @()
foreach ($dir in @($Standalone, $Portable)) {
    $zip = "$dir.zip"
    Compress-Archive -Path "$dir/*" -DestinationPath $zip -Force
    foreach ($f in @(Get-ChildItem $dir -Recurse -File) + @(Get-Item $zip)) {
        $h = (Get-FileHash $f.FullName -Algorithm SHA256).Hash.ToLower()
        $rel = $f.FullName.Substring($Dist.Length + 1)
        $hashes += "$h  $rel"
    }
}
$hashes | Set-Content -Path (Join-Path $Dist "SHA256SUMS.txt") -Encoding UTF8
Copy-Item (Join-Path $Root "docs/SBOM.md") $Dist -Force -ErrorAction SilentlyContinue

Write-Host ""
Write-Host "== dist =="
Get-ChildItem $Dist | Format-Table Name, Length, LastWriteTime
Write-Host "packaging complete: $Dist"
