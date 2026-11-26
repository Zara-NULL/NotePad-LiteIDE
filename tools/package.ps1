# SPDX-License-Identifier: MIT
# Release packaging for NotePad-LiteIDE v1.4.2 (Q-05 / BR-07 / RAC-10 / RAC-51 / RAC-60).
#
# Produces two genuinely different products:
#   * release-standalone : single .exe with embedded themes (NPIDE_STANDALONE_EMBED_ONLY=ON)
#   * release-portable   : .exe + portable.flag + external themes/ directory
#
# v1.3.0 gates (SIZE-R8-01 / DOC-R8-01 / DOC-R8-02):
#   * both executables must stay <= 6,500 KB (compressed Tree-sitter tables);
#   * the packaged directories must be clean (no userdata/, no logs, no cache).
#
# Tool locations (CMake, dumpbin, VS generator) are discovered through the
# official vswhere.exe instead of hard-coded Visual Studio paths (NFR-10).
param(
    [string]$Version = "",
    [switch]$SkipBuild
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $PSScriptRoot
Set-Location $Root

# v1.4.2 (CLEAN-R11-01): derive the version from CMakeLists.txt unless the caller
# pinned one explicitly, so the package names, SBOM gate and VERSIONINFO can never
# drift apart again.
if (-not $Version) {
    $Version = (Select-String -Path (Join-Path $Root "CMakeLists.txt") -Pattern '^    VERSION ([0-9][0-9.]*)$' |
        Select-Object -First 1).Matches[0].Groups[1].Value
    if (-not $Version) { throw "cannot detect project version from CMakeLists.txt" }
    Write-Host "[package] version detected from CMakeLists.txt: $Version"
}

# ---------------------------------------------------------------- toolchain
$VsWhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $VsWhere)) { throw "vswhere.exe not found (Visual Studio Installer missing)" }

$VsVersion = (& $VsWhere -latest -products '*' -property installationVersion | Select-Object -First 1)
$VsMajor = ($VsVersion -split '\.')[0]
switch ($VsMajor) {
    "18" { $Generator = "Visual Studio 18 2026" }
    "17" { $Generator = "Visual Studio 17 2022" }
    "16" { $Generator = "Visual Studio 16 2019" }
    default { throw "unsupported Visual Studio major version: $VsVersion" }
}
$env:NPIDE_CMAKE_GENERATOR = $Generator
Write-Host "== Visual Studio $VsVersion -> generator '$Generator'"

$Cmake = (& $VsWhere -latest -products '*' -find 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe' | Select-Object -First 1)
if (-not $Cmake -or -not (Test-Path $Cmake)) {
    $Cmake = (Get-Command cmake.exe -ErrorAction SilentlyContinue).Source
}
if (-not $Cmake -or -not (Test-Path $Cmake)) { throw "cmake.exe not found" }
$env:PATH = "$(Split-Path -Parent $Cmake);$env:PATH"
Write-Host "== cmake: $Cmake"

$Dumpbin = (& $VsWhere -latest -products '*' -find 'VC\Tools\MSVC\*\bin\Hostx64\x64\dumpbin.exe' | Select-Object -Last 1)
if (-not $Dumpbin -or -not (Test-Path $Dumpbin)) { throw "dumpbin.exe not found" }
Write-Host "== dumpbin: $Dumpbin"

# v1.3.0 (SR-17): the release configure step compresses the Tree-sitter parse
# tables and therefore needs Python 3 (standard library only).
$Python = $env:NPIDE_PYTHON
if (-not $Python) {
    foreach ($candidate in @("python3.exe", "python.exe", "py.exe")) {
        $found = (Get-Command $candidate -ErrorAction SilentlyContinue | Select-Object -First 1)
        if ($found) { $Python = $found.Source; break }
    }
}
if (-not $Python -or -not (Test-Path $Python)) {
    throw "Python 3 is required for the v1.3.0 grammar-table compression (set NPIDE_PYTHON)"
}
Write-Host "== python: $Python"

# ------------------------------------------------------------------- build
$StandaloneDir = Join-Path $Root "build/release-standalone"
$PortableDir = Join-Path $Root "build/release-portable"
if (-not $SkipBuild) {
    foreach ($preset in @("release-standalone", "release-portable")) {
        Write-Host "== configure+build $preset"
        & $Cmake --preset $preset -G $Generator "-DNPIDE_PYTHON=$Python" -DNPIDE_GRAMMAR_COMPRESS=ON
        if ($LASTEXITCODE -ne 0) { throw "configure failed for $preset" }
    }
    & $Cmake --build $StandaloneDir --config Release --parallel 4
    if ($LASTEXITCODE -ne 0) { throw "build failed: standalone" }
    & $Cmake --build $PortableDir --config Release --parallel 4
    if ($LASTEXITCODE -ne 0) { throw "build failed: portable" }
}

$StandaloneExe = Join-Path $StandaloneDir "Release/NotePadLiteIDE.exe"
$PortableExe = Join-Path $PortableDir "Release/NotePadLiteIDE.exe"
foreach ($exe in @($StandaloneExe, $PortableExe)) {
    if (-not (Test-Path $exe)) { throw "missing product: $exe" }
}

# --------------------------------------------------------------- dist layout
# v1.4.1 (SBOM-R10-01 / BR-89): regenerate the SBOM before packaging so the copy
# shipped in every product always matches the current Dependencies.lock (the
# v1.4.0 generator bug shipped an empty table because docs/SBOM.md went stale).
$SbomScript = Join-Path $Root "tools/gen_sbom.sh"
if (Get-Command bash.exe -ErrorAction SilentlyContinue) {
    & bash.exe $SbomScript 2>&1 | ForEach-Object { Write-Host "[sbom] $_" }
} else {
    Write-Warning "[sbom] bash not found; keeping the existing docs/SBOM.md"
}
$SbomPath = Join-Path $Root "docs/SBOM.md"
if (Test-Path $SbomPath) {
    $sbomText = Get-Content -LiteralPath $SbomPath -Raw
    if ($sbomText -match "MISSING" -or $sbomText -notmatch "v$([regex]::Escape($Version))") {
        throw "SBOM gate failed: docs/SBOM.md contains MISSING entries or is not v$Version"
    }
}
$Dist = Join-Path $Root "dist"
if (Test-Path $Dist) { Remove-Item $Dist -Recurse -Force }
$StandalonePkg = Join-Path $Dist "NotePad-LiteIDE-$Version-standalone"
$PortablePkg = Join-Path $Dist "NotePad-LiteIDE-$Version-portable"
New-Item -ItemType Directory -Path $StandalonePkg, $PortablePkg | Out-Null

Copy-Item $StandaloneExe (Join-Path $StandalonePkg "NotePadLiteIDE.exe")
Copy-Item (Join-Path $Root "README.md") $StandalonePkg -Force -ErrorAction SilentlyContinue
Copy-Item (Join-Path $Root "docs/SBOM.md") $StandalonePkg -Force -ErrorAction SilentlyContinue
# Deliberately NO themes/ directory: the standalone build embeds its themes.

Copy-Item $PortableExe (Join-Path $PortablePkg "NotePadLiteIDE.exe")
New-Item -ItemType File -Path (Join-Path $PortablePkg "portable.flag") | Out-Null
Copy-Item (Join-Path $Root "resources/themes") (Join-Path $PortablePkg "themes") -Recurse -Force
# v1.2.0: the portable payload also ships the user-editable declarative syntax
# rules and the optional LSP server manifest (both are read only from the
# product directory; the standalone single-exe keeps them embedded/absent).
Copy-Item (Join-Path $Root "resources/syntaxes") (Join-Path $PortablePkg "syntaxes") -Recurse -Force
Copy-Item (Join-Path $Root "resources/lsp") (Join-Path $PortablePkg "lsp") -Recurse -Force
Copy-Item (Join-Path $Root "README.md") $PortablePkg -Force -ErrorAction SilentlyContinue
Copy-Item (Join-Path $Root "docs/SBOM.md") $PortablePkg -Force -ErrorAction SilentlyContinue

# ------------------------------------------------------- PE hardening audit
$SystemDllWhitelist = @(
    "KERNEL32.dll", "USER32.dll", "ADVAPI32.dll", "SHELL32.dll", "d2d1.dll",
    "DWrite.dll", "dwmapi.dll", "GDI32.dll", "ole32.dll", "IMM32.dll",
    "COMDLG32.dll", "VERSION.dll", "WINTRUST.dll", "CRYPT32.dll", "OLEAUT32.dll",
    "SHLWAPI.dll", "UXTHEME.dll", "COMCTL32.dll", "SHCORE.dll", "MSIMG32.dll",
    "D3D11.dll", "DXGI.dll", "dcomp.dll", "D3D10Warp.dll", "d3dcompiler_47.dll",
    "PROPSYS.dll", "bcrypt.dll", "ncrypt.dll", "CABINET.dll",
    "api-ms-win-crt-runtime-l1-1-0.dll", "api-ms-win-crt-heap-l1-1-0.dll",
    "api-ms-win-crt-string-l1-1-0.dll", "api-ms-win-crt-stdio-l1-1-0.dll",
    "api-ms-win-crt-math-l1-1-0.dll", "api-ms-win-crt-locale-l1-1-0.dll",
    "api-ms-win-crt-convert-l1-1-0.dll", "api-ms-win-crt-filesystem-l1-1-0.dll",
    "api-ms-win-crt-environment-l1-1-0.dll", "api-ms-win-crt-time-l1-1-0.dll",
    "api-ms-win-crt-utility-l1-1-0.dll", "api-ms-win-crt-multibyte-l1-1-0.dll",
    "api-ms-win-crt-process-l1-1-0.dll", "api-ms-win-crt-private-l1-1-0.dll",
    "api-ms-win-core-synch-l1-2-0.dll"
)

function Write-PeAudit {
    param([string]$ExePath, [string]$Label, [string]$ReportPath)
    $lines = @()
    $lines += "PE hardening audit - NotePad-LiteIDE v$Version ($Label)"
    $lines += "generated: $(Get-Date -Format o)"
    $lines += "binary: $ExePath"
    $hash = (Get-FileHash $ExePath -Algorithm SHA256).Hash.ToLower()
    $lines += "sha256: $hash"
    $vi = (Get-Item $ExePath).VersionInfo
    $lines += "file_version: $($vi.FileVersion) / product_version: $($vi.ProductVersion)"
    $lines += "company: $($vi.CompanyName)"
    $lines += ""

    $headers = & $Dumpbin -headers $ExePath 2>&1 | Out-String
    $loadcfg = & $Dumpbin -loadconfig $ExePath 2>&1 | Out-String
    $deps = & $Dumpbin -dependents $ExePath 2>&1 | Out-String

    $guardCount = 0
    $securityCookieOk = $false
    # dumpbin prints "<value> <label>" pairs on the same line.
    if ($loadcfg -match '([0-9A-Fa-f]+) +Guard CF function count') {
        $guardCount = [Convert]::ToInt64($Matches[1], 16)
    }
    if ($loadcfg -match '([0-9A-Fa-f]{8,16}) +Security Cookie') {
        $securityCookieOk = ([Convert]::ToUInt64($Matches[1], 16) -ne 0)
    }

    $checks = [ordered]@{
        "ASLR Dynamic base"     = ($headers -match "Dynamic base")
        "DEP NX compatible"     = ($headers -match "NX compatible")
        "Control Flow Guard"    = ($headers -match "Control Flow Guard")
        "High Entropy VA"       = ($headers -match "High Entropy Virtual Addresses")
        "Security Cookie (/GS)" = $securityCookieOk
        "CFG Guard table"       = (($loadcfg -match "Guard CF function table") -and ($guardCount -gt 0))
    }
    $lines += "== Hardening checks =="
    $allOk = $true
    foreach ($key in $checks.Keys) {
        $state = if ($checks[$key]) { "PASS" } else { "FAIL" }
        if (-not $checks[$key]) { $allOk = $false }
        $lines += ("{0,-24} {1}" -f $key, $state)
    }
    $lines += ""
    $lines += "== Load Config evidence (dumpbin -loadconfig) =="
    foreach ($raw in ($loadcfg -split "`n")) {
        if ($raw -match "Security Cookie|Guard CF|Guard Flags") {
            $lines += ("  " + $raw.Trim())
        }
    }
    $lines += ""

    $imported = @()
    foreach ($line in ($deps -split "`n")) {
        if ($line -match '^\s*([A-Za-z0-9_\-.]+\.dll)\s*$') { $imported += $Matches[1] }
        elseif ($line -match '([A-Za-z0-9_\-.]+\.dll)') { $imported += $Matches[1] }
    }
    $imported = $imported | Select-Object -Unique | Sort-Object
    $nonSystem = @()
    foreach ($dll in $imported) {
        if ($SystemDllWhitelist -notcontains $dll) { $nonSystem += $dll }
    }
    $lines += "== Imported DLLs =="
    foreach ($dll in $imported) { $lines += "  $dll" }
    $lines += ""
    $lines += "== Non-system dependencies (must be empty for /MT static CRT) =="
    if ($nonSystem.Count -eq 0) {
        $lines += "  (none)  PASS"
    } else {
        foreach ($dll in $nonSystem) { $lines += "  $dll  FAIL" }
        $allOk = $false
    }
    $lines += ""
    try {
        $sig = Get-AuthenticodeSignature $ExePath
        $lines += "authenticode: $($sig.Status) (unsigned builds are expected; see RSK-09)"
    } catch {
        $lines += "authenticode: unavailable"
    }
    $lines += ""
    $lines += if ($allOk) { "RESULT: PASS" } else { "RESULT: FAIL" }
    $lines | Set-Content -Path $ReportPath -Encoding UTF8
    return $allOk
}

$standaloneOk = Write-PeAudit -ExePath (Join-Path $StandalonePkg "NotePadLiteIDE.exe") `
    -Label "standalone" -ReportPath (Join-Path $Dist "PE-HARDENING-REPORT-standalone.txt")
$portableOk = Write-PeAudit -ExePath (Join-Path $PortablePkg "NotePadLiteIDE.exe") `
    -Label "portable" -ReportPath (Join-Path $Dist "PE-HARDENING-REPORT-portable.txt")

# ---------------------------------------- v1.3.0 size + packaged-cleanliness gates
# SIZE-R8-01: compressed Tree-sitter tables must keep the release image <= 6,500 KB.
# DOC-R8-01: the extracted directories must never carry runtime state (userdata/,
# logs, caches) - the eighth review found a stale userdata/ directory in dist/.
$SizeLimitBytes = 6500 * 1024
$sizeOk = $true
$cleanOk = $true
$gateLines = @("NotePad-LiteIDE v$Version - size & cleanliness gates", "")
foreach ($pair in @(
    @("standalone", (Join-Path $StandalonePkg "NotePadLiteIDE.exe")),
    @("portable", (Join-Path $PortablePkg "NotePadLiteIDE.exe"))
)) {
    $label = $pair[0]
    $exe = $pair[1]
    $bytes = (Get-Item $exe).Length
    $kb = [math]::Round($bytes / 1024.0, 1)
    $ok = $bytes -le $SizeLimitBytes
    if (-not $ok) { $sizeOk = $false }
    $gateLines += ("{0,-10} exe: {1,9} KB ({2,10} bytes)  gate {3} KB  -> {4}" -f `
            $label, $kb, $bytes, ($SizeLimitBytes / 1024), $(if ($ok) { "PASS" } else { "FAIL" }))
}
$junkNames = @("userdata", "NotePadLiteIDE.log", "config.json", "session.json",
               "toolchain-cache.json")
foreach ($pkg in @($StandalonePkg, $PortablePkg)) {
    $hits = @(Get-ChildItem $pkg -Recurse -Force -ErrorAction SilentlyContinue |
            Where-Object { $junkNames -contains $_.Name })
    if ($hits.Count -gt 0) {
        $cleanOk = $false
        $gateLines += ("{0}: stray runtime files -> FAIL ({1})" -f
                (Split-Path -Leaf $pkg), (($hits | ForEach-Object { $_.FullName }) -join "; "))
    } else {
        $gateLines += ("{0}: no runtime residue -> PASS" -f (Split-Path -Leaf $pkg))
    }
}
$gateLines += ""
$gateLines += ("RESULT: {0}" -f $(if ($sizeOk -and $cleanOk) { "PASS" } else { "FAIL" }))
$gateLines | Set-Content -Path (Join-Path $Dist "SIZE-AND-CLEANLINESS-REPORT.txt") -Encoding UTF8
$gateLines | ForEach-Object { Write-Host $_ }
if (-not $sizeOk) {
    throw "executable size gate failed (SIZE-R8-01, limit 6,500 KB) - see dist/SIZE-AND-CLEANLINESS-REPORT.txt"
}
if (-not $cleanOk) {
    throw "packaged directory cleanliness gate failed (DOC-R8-01) - see dist/SIZE-AND-CLEANLINESS-REPORT.txt"
}

# ------------------------------------------------------------ hashes + zips
$standaloneHash = (Get-FileHash (Join-Path $StandalonePkg "NotePadLiteIDE.exe") -Algorithm SHA256).Hash.ToLower()
$portableHash = (Get-FileHash (Join-Path $PortablePkg "NotePadLiteIDE.exe") -Algorithm SHA256).Hash.ToLower()
$dualProductsDiffer = ($standaloneHash -ne $portableHash)
if (-not $dualProductsDiffer) {
    Write-Warning "standalone and portable binaries have identical SHA256 - dual-product differentiation FAILED"
}

$hashes = @()
foreach ($dir in @($StandalonePkg, $PortablePkg)) {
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

$summary = @(
    "NotePad-LiteIDE v$Version packaging summary",
    "standalone exe sha256: $standaloneHash",
    "portable   exe sha256: $portableHash",
    "standalone PE audit: $(if ($standaloneOk) { 'PASS' } else { 'FAIL' })",
    "portable   PE audit: $(if ($portableOk) { 'PASS' } else { 'FAIL' })",
    ("dual products differ: {0}" -f $dualProductsDiffer),
    ("standalone has external themes dir: {0}" -f (Test-Path (Join-Path $StandalonePkg "themes"))),
    ("portable has themes dir: {0}" -f (Test-Path (Join-Path $PortablePkg "themes"))),
    ("executable size gate (<= 6,500 KB): {0}" -f $(if ($sizeOk) { 'PASS' } else { 'FAIL' })),
    ("packaged cleanliness gate: {0}" -f $(if ($cleanOk) { 'PASS' } else { 'FAIL' }))
)
$summary | Set-Content -Path (Join-Path $Dist "PACKAGING-SUMMARY.txt") -Encoding UTF8

Write-Host ""
$summary | ForEach-Object { Write-Host $_ }
Write-Host ""
Get-ChildItem $Dist | Format-Table Name, Length, LastWriteTime
if (-not $standaloneOk -or -not $portableOk -or -not $dualProductsDiffer) {
    throw "packaging audit failed - see dist/PE-HARDENING-REPORT-*.txt"
}
Write-Host "packaging complete: $Dist"
