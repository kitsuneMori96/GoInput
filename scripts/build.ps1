<#
.SYNOPSIS
    Developer loop for GoInput (Blood workspace): check, test, lint, build and loopback smoke test.

.DESCRIPTION
    Prepares the Blood/Clang/MSVC environment and runs the selected task from the workspace root.
    MSVC is only needed once C shims are linked into the packages.

    Discovery order:
      Blood:  -Blood parameter, $env:BLOOD_EXE, `blood` on PATH, D:\soft\SDK\blood\bin,
              %LOCALAPPDATA%\Programs\Blood\bin, %USERPROFILE%\.blood\bin
      Clang:  $env:BLOOD_CC, `clang.exe` on PATH, D:\soft\SDK\llvm_admin\LLVM\bin,
              %ProgramFiles%\LLVM\bin

.PARAMETER Task
    all (default): check, test, lint, build, e2e smoke.
    check: typecheck and ownership.
    test:  unit tests (use -TestFilter to run a subset).
    lint:  soundness, style and dead-code lints.
    build: compile goagent.exe and gosender.exe into -OutDir.
    e2e:   build, then run scripts/smoke.ps1 against the freshly built binaries.

.PARAMETER TestFilter
    Substring passed to `blood test -k` to run only matching tests.

.PARAMETER OutDir
    Output directory for built binaries (default: <repo>/build).

.EXAMPLE
    pwsh -NoProfile -File scripts/build.ps1
    pwsh -NoProfile -File scripts/build.ps1 -Task test -TestFilter ballistics
    pwsh -NoProfile -File scripts/build.ps1 -Task build -OutDir $env:TEMP\goinput-build
#>
[CmdletBinding()]
param(
    [ValidateSet('all', 'check', 'test', 'lint', 'build', 'e2e')]
    [string]$Task = 'all',
    [string]$Blood = '',
    [string]$OutDir = '',
    [string]$TestFilter = ''
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8

$repoRoot = Split-Path -Parent $PSScriptRoot
Set-Location $repoRoot
if (-not $OutDir) { $OutDir = Join-Path $repoRoot 'build' }

function Find-Executable {
    param([string[]]$Candidates, [string]$Label)
    foreach ($c in $Candidates) {
        if ([string]::IsNullOrWhiteSpace($c)) { continue }
        if (Test-Path -LiteralPath $c -PathType Leaf) { return (Resolve-Path -LiteralPath $c).Path }
    }
    $cmd = Get-Command $Label -ErrorAction SilentlyContinue
    if ($null -ne $cmd) { return $cmd.Source }
    return $null
}

$bloodExe = Find-Executable -Candidates @(
    $Blood,
    $env:BLOOD_EXE,
    'D:\soft\SDK\blood\bin\blood.exe',
    $(if ($env:LOCALAPPDATA) { Join-Path $env:LOCALAPPDATA 'Programs\Blood\bin\blood.exe' }),
    $(if ($env:USERPROFILE) { Join-Path $env:USERPROFILE '.blood\bin\blood.exe' })
) -Label 'blood.exe'
if (-not $bloodExe) { throw 'blood.exe not found; install Blood 0.0.25 or pass -Blood <path>.' }
$bloodDir = Split-Path -Parent $bloodExe
if (($env:PATH -split ';') -notcontains $bloodDir) { $env:PATH = "$bloodDir;$env:PATH" }

$clangExe = Find-Executable -Candidates @(
    $env:BLOOD_CC,
    'D:\soft\SDK\llvm_admin\LLVM\bin\clang.exe',
    $(if (${env:ProgramFiles}) { Join-Path ${env:ProgramFiles} 'LLVM\bin\clang.exe' })
) -Label 'clang.exe'
if (-not $clangExe) { throw 'clang.exe not found; set BLOOD_CC or put LLVM on PATH.' }
$clangDir = Split-Path -Parent $clangExe
$env:BLOOD_CC = $clangExe
if (($env:PATH -split ';') -notcontains $clangDir) { $env:PATH = "$clangDir;$env:PATH" }
# Surface Go (Pentium Gold 4415Y, Kaby Lake-Y) has no AVX2; the default x86-64-v3 build dies with
# 0xC000001D (illegal instruction) there. `generic` keeps the binary runnable on both machines.
if (-not $env:BLOOD_CPU) { $env:BLOOD_CPU = 'generic' }

# MSVC include/lib environment for packages that link C shims.
if (-not ($env:INCLUDE -and $env:LIB)) {
    $vcvarsCandidates = @('D:\soft\BuildTools\VC\Auxiliary\Build\vcvars64.bat')
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path -LiteralPath $vswhere -PathType Leaf) {
        $installPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2>$null | Select-Object -First 1
        if ($installPath) { $vcvarsCandidates = @((Join-Path $installPath 'VC\Auxiliary\Build\vcvars64.bat')) + $vcvarsCandidates }
    }
    $vcvars = $vcvarsCandidates | Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } | Select-Object -First 1
    if ($vcvars) {
        $vcEnvLines = & cmd.exe /c "call `"$vcvars`" >nul 2>&1 && set"
        if ($LASTEXITCODE -eq 0) {
            $keep = @('INCLUDE', 'LIB', 'LIBPATH', 'PATH', 'WindowsSdkDir', 'WindowsSDKVersion', 'VCToolsInstallDir', 'VCToolsVersion', 'UCRTVersion', 'VCINSTALLDIR')
            foreach ($line in $vcEnvLines) {
                $eq = $line.IndexOf('=')
                if ($eq -le 0) { continue }
                $name = $line.Substring(0, $eq)
                if ($keep -contains $name) { Set-Item -Path "env:$name" -Value $line.Substring($eq + 1) }
            }
            $env:PATH = ((@($bloodDir, $clangDir) + ($env:PATH -split ';') | Select-Object -Unique) -join ';')
        }
    }
}

function Invoke-Blood {
    param([string[]]$Arguments)
    Write-Host "> blood $($Arguments -join ' ')"
    & $bloodExe @Arguments
    if ($LASTEXITCODE -ne 0) { throw "blood $($Arguments[0]) failed with exit code $LASTEXITCODE" }
}

function Assert-NotRunning {
    param([string]$Path)
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return }
    try {
        $stream = [System.IO.File]::Open($Path, [System.IO.FileMode]::Open, [System.IO.FileAccess]::ReadWrite, [System.IO.FileShare]::None)
        $stream.Dispose()
    } catch {
        throw "$Path is in use (stop the running process or pass -OutDir <dir>): $($_.Exception.Message)"
    }
}

$steps = switch ($Task) {
    'all' { @('check', 'test', 'lint', 'build', 'smoke') }
    'e2e' { @('build', 'smoke') }
    default { @($Task) }
}

$smokeScript = Join-Path $PSScriptRoot 'smoke.ps1'
$timings = [System.Collections.Generic.List[string]]::new()
foreach ($step in $steps) {
    $watch = [System.Diagnostics.Stopwatch]::StartNew()
    Write-Host "== $step =="
    try {
        switch ($step) {
            'check' { Invoke-Blood -Arguments @('check') }
            'test' {
                $args = @('test')
                if ($TestFilter) { $args += @('-k', $TestFilter) }
                Invoke-Blood -Arguments $args
            }
            'lint' {
                $files = Get-ChildItem -LiteralPath $repoRoot -Recurse -Filter '*.blood' -File |
                    Where-Object { $_.FullName -notmatch '[\\/]\.blood[\\/]' } |
                    Sort-Object FullName |
                    ForEach-Object { $_.FullName.Substring($repoRoot.Length + 1) }
                Invoke-Blood -Arguments (@('lint') + $files)
            }
            'build' {
                New-Item -ItemType Directory -Path $OutDir -Force | Out-Null
                $agentOut = Join-Path $OutDir 'goagent.exe'
                $senderOut = Join-Path $OutDir 'gosender.exe'
                Assert-NotRunning -Path $agentOut
                Assert-NotRunning -Path $senderOut
                Invoke-Blood -Arguments @('build', 'agent.main', '-o', $agentOut)
                Invoke-Blood -Arguments @('build', 'sender.main', '-o', $senderOut)
            }
            'smoke' {
                & $smokeScript -OutDir $OutDir
            }
        }
    } catch {
        Write-Host ("== {0} FAILED after {1:n1}s ==" -f $step, $watch.Elapsed.TotalSeconds)
        throw
    }
    $elapsed = $watch.Elapsed.TotalSeconds
    $timings.Add(("{0} {1:n1}s" -f $step, $elapsed))
    Write-Host ("== {0} ok ({1:n1}s) ==" -f $step, $elapsed)
}
Write-Host ("done: {0} [{1}]" -f $Task, ($timings -join ', '))
