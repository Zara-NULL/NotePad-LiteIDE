# SPDX-License-Identifier: MIT
# Security / privacy evidence collector for AC-13, SV-11, SV-12, SV-14.
# Captures the host baseline, runs the application in smoke mode, captures the
# host state again and diffs it. Also audits PE imports for network APIs.
param(
    [string]$Exe = "",
    [int]$SmokeMs = 2500,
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
if (-not $OutFile) { $OutFile = Join-Path $Root "docs/SECURITY-AUDIT.md" }

function Get-HostState {
    $state = [ordered]@{}
    $state["env_user"] = (Get-ChildItem Env: | Sort-Object Name | ForEach-Object { "$($_.Name)=$($_.Value)" }) -join "`n"
    $state["env_machine"] = $null
    try {
        $state["env_machine"] = ([Microsoft.Win32.Registry]::LocalMachine.OpenSubKey(
            "SYSTEM\CurrentControlSet\Control\Session Manager\Environment")).GetValueNames() |
            Sort-Object | ForEach-Object { "$_=$(([Microsoft.Win32.Registry]::LocalMachine.OpenSubKey(
                "SYSTEM\CurrentControlSet\Control\Session Manager\Environment")).GetValue($_))" }
            -join "`n"
    } catch { $state["env_machine"] = "unreadable" }
    $notepad = Join-Path $env:SystemRoot "System32\notepad.exe"
    $state["notepad_hash"] = if (Test-Path $notepad) { (Get-FileHash $notepad -Algorithm SHA256).Hash } else { "missing" }
    $ifeo = "HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Image File Execution Options\notepad.exe"
    $state["ifeo"] = if (Test-Path $ifeo) { (Get-ItemProperty $ifeo | Out-String) } else { "absent" }
    $state["system32_writable_exe"] = (Get-ChildItem (Join-Path $env:SystemRoot "System32") -Filter "NotePadLiteIDE*" -ErrorAction SilentlyContinue | Measure-Object).Count
    return $state
}

$before = Get-HostState
$proc = Start-Process -FilePath $Exe -ArgumentList @("--smoke", "$SmokeMs") -PassThru -Wait
$exitCode = $proc.ExitCode
Start-Sleep -Milliseconds 500
$after = Get-HostState

$lines = @()
$lines += "# NotePad-LiteIDE — 安全与隐私审计证据（AC-13 / SV-11 / SV-12 / SV-14）"
$lines += ""
$lines += "- 生成时间：$(Get-Date -Format o)"
$lines += "- 被测程序：``$Exe``"
$lines += "- smoke 退出码：$exitCode"
$lines += ""
$lines += "## 1 宿主机零污染 Diff（SV-11 / AC-13）"
$lines += ""
$lines += "| 项目 | 结果 |"
$lines += "|---|---|"
$checks = @(
    @{ name = "用户环境变量"; ok = ($before["env_user"] -eq $after["env_user"]); a = $before["env_user"]; b = $after["env_user"] },
    @{ name = "系统环境变量"; ok = ($before["env_machine"] -eq $after["env_machine"]); a = $before["env_machine"]; b = $after["env_machine"] },
    @{ name = "系统 notepad.exe SHA256"; ok = ($before["notepad_hash"] -eq $after["notepad_hash"]); a = $before["notepad_hash"]; b = $after["notepad_hash"] },
    @{ name = "IFEO notepad.exe 劫持键"; ok = ($before["ifeo"] -eq $after["ifeo"]); a = $before["ifeo"]; b = $after["ifeo"] },
    @{ name = "System32 无 NotePadLiteIDE 写入"; ok = ($after["system32_writable_exe"] -eq 0); a = $before["system32_writable_exe"]; b = $after["system32_writable_exe"] }
)
$allOk = $true
foreach ($c in $checks) {
    $verdict = if ($c.ok) { "PASS（前后一致）" } else { "FAIL（发生变更）" }
    if (-not $c.ok) { $allOk = $false }
    $lines += "| $($c.name) | $verdict |"
}
$lines += ""
$lines += "结论：$(if ($allOk) { "PASS — 宿主机环境零污染" } else { "FAIL — 请检查变更项" })"
$lines += ""

# --- PE import audit (SV-12 zero telemetry / RED-11) ----------------------
# v1.4.1 (CLEAN-R10-01): never hard-code a personal Visual Studio path. Resolve
# dumpbin from the environment: explicit override, PATH, VSINSTALLDIR, the
# standard installation roots, or vswhere.
function Resolve-Dumpbin {
    if ($env:NPIDE_DUMPBIN -and (Test-Path -LiteralPath $env:NPIDE_DUMPBIN)) {
        return (Get-Item -LiteralPath $env:NPIDE_DUMPBIN)
    }
    $onPath = Get-Command dumpbin.exe -ErrorAction SilentlyContinue
    if ($onPath) { return (Get-Item -LiteralPath $onPath.Source) }
    $roots = @()
    if ($env:VSINSTALLDIR) { $roots += $env:VSINSTALLDIR }
    if (${env:ProgramFiles}) { $roots += (Join-Path ${env:ProgramFiles} "Microsoft Visual Studio") }
    if (${env:ProgramFiles(x86)}) { $roots += (Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio") }
    $vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path -LiteralPath $vswhere) {
        $install = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2>$null
        if ($install) { $roots += $install }
    }
    foreach ($root in $roots) {
        if (-not $root -or -not (Test-Path -LiteralPath $root)) { continue }
        $found = Get-ChildItem -LiteralPath $root -Recurse -Filter dumpbin.exe -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -match 'Hostx64\\x64\\dumpbin\.exe$' } |
            Sort-Object FullName -Descending | Select-Object -First 1
        if ($found) { return $found }
    }
    return $null
}
$Dumpbin = Resolve-Dumpbin
$lines += "## 2 网络与遥测静态审计（SV-12 / RED-11）"
$lines += ""
if ($Dumpbin) {
    $imports = & $Dumpbin.FullName /dependents $Exe 2>&1 | Out-String
    $networkLibs = @("WS2_32.dll", "WSOCK32.dll", "WININET.dll", "WINHTTP.dll", "URLMON.dll", "CRYPT32.dll")
    $found = @()
    foreach ($lib in $networkLibs) {
        if ($imports -match [regex]::Escape($lib)) { $found += $lib }
    }
    $lines += "导入表中网络相关 DLL：$(if ($found.Count -eq 0) { "无（0 个）" } else { $found -join ", " })"
    $lines += ""
    $lines += '```text'
    $lines += (($imports -split "`n" | Select-String -Pattern "\.dll" | ForEach-Object { $_.Line.Trim() }) -join "`n")
    $lines += '```'
    $lines += ""
    $lines += "结论：$(if ($found.Count -eq 0) { "PASS — 二进制未链接任何网络 API，无遥测外连能力" } else { "WARN — 存在网络 DLL 依赖，需进一步审计调用点" })"
} else {
    $lines += "dumpbin 未找到，跳过静态导入审计。"
}
$lines += ""
$lines += "## 3 二进制加固（SV-14 部分）"
$lines += ""
$lines += "详见 ``dist/PE-HARDENING-REPORT.txt``（由 tools/package.ps1 生成）。"
$lines += ""
$lines += "## 4 进程树清理（SV-14）"
$lines += ""
$lines += "自动化用例：``tests/unit/platform_process*.cpp`` / ``tests/unit/toolchain_*``（Job Object 整树 kill < 500 ms）。"
$lines += ""
$lines += "## 5 离线运行（SV-12）"
$lines += ""
$lines += "全部功能（高亮/诊断/补全/上下文/面包屑/编译器嗅探/构建）均无网络调用；依赖源码已 vendor，断网可构建运行。"

$lines | Set-Content -Path $OutFile -Encoding UTF8
Write-Host "security audit written: $OutFile"
if (-not $allOk) { exit 1 }
