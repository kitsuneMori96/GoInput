<#
.SYNOPSIS
    Loopback smoke test for GoInput: real goagent.exe + gosender.exe over 127.0.0.1.

.DESCRIPTION
    Starts the built agent with --once on a free local port, runs the sender in --paused mode for
    two seconds so it cannot take over the desktop mouse, and checks the handshake, heartbeat and
    graceful shutdown markers in both logs. Temporary logs stay under %TEMP%\opencode.

.PARAMETER OutDir
    Directory containing goagent.exe and gosender.exe (default: repository build/).

.PARAMETER KeepLogs
    Keep the temporary log directory and print its path for troubleshooting.

.EXAMPLE
    pwsh -NoProfile -File scripts/smoke.ps1 -OutDir build
#>
[CmdletBinding()]
param(
    [string]$OutDir = '',
    [switch]$KeepLogs
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8

$repoRoot = Split-Path -Parent $PSScriptRoot
if (-not $OutDir) { $OutDir = Join-Path $repoRoot 'build' }
$OutDir = (Resolve-Path -LiteralPath $OutDir).Path
$agentExe = Join-Path $OutDir 'goagent.exe'
$senderExe = Join-Path $OutDir 'gosender.exe'
foreach ($exe in @($agentExe, $senderExe)) {
    if (-not (Test-Path -LiteralPath $exe -PathType Leaf)) {
        throw "missing $exe; run scripts/build.ps1 -Task build first"
    }
}

# Ask the OS for a free localhost TCP port (the agent also binds the same UDP port).
$probe = [System.Net.Sockets.TcpListener]::new([System.Net.IPAddress]::Loopback, 0)
$probe.Start()
$port = ([System.Net.IPEndPoint]$probe.LocalEndpoint).Port
$probe.Stop()

$token = 'gi-smoke-' + [Guid]::NewGuid().ToString('N').Substring(0, 16)
$logDir = Join-Path $env:TEMP "opencode\gi-smoke-$PID"
New-Item -ItemType Directory -Path $logDir -Force | Out-Null
$agentOut = Join-Path $logDir 'agent.out.txt'
$agentErr = Join-Path $logDir 'agent.err.txt'
$senderOut = Join-Path $logDir 'sender.out.txt'
$senderErr = Join-Path $logDir 'sender.err.txt'
$emptyIn = Join-Path $logDir 'empty.stdin'
[System.IO.File]::WriteAllBytes($emptyIn, [byte[]]@())

$agent = $null
$sender = $null

function Read-Log {
    param([string]$Path)
    if (Test-Path -LiteralPath $Path -PathType Leaf) {
        return [System.IO.File]::ReadAllText($Path)
    }
    return ''
}

try {
    $agent = Start-Process -FilePath $agentExe -ArgumentList @(
        '--bind', '127.0.0.1', '--port', "$port", '--token', $token, '--log', '--once'
    ) -RedirectStandardOutput $agentOut -RedirectStandardError $agentErr -PassThru -WindowStyle Hidden

    $deadline = [DateTime]::UtcNow.AddSeconds(5)
    $ready = $false
    while ([DateTime]::UtcNow -lt $deadline) {
        if ($agent.HasExited) { break }
        # The redirect target is held open exclusively while the process runs; poll its size
        # instead of reading it until after exit.
        $info = [System.IO.FileInfo]::new($agentOut)
        if ($info.Exists -and $info.Length -gt 0) {
            $ready = $true
            break
        }
        Start-Sleep -Milliseconds 25
    }
    if (-not $ready) {
        throw "agent did not start listening on 127.0.0.1:$port`nagent stdout:`n$(Read-Log $agentOut)`nagent stderr:`n$(Read-Log $agentErr)"
    }

    $sender = Start-Process -FilePath $senderExe -ArgumentList @(
        '--addr', "127.0.0.1:$port", '--no-discover', '--token', $token, '--seconds', '2', '--paused'
    ) -RedirectStandardInput $emptyIn -RedirectStandardOutput $senderOut -RedirectStandardError $senderErr -PassThru -WindowStyle Hidden
    if (-not $sender.WaitForExit(15000)) {
        throw 'sender did not exit within 15s'
    }
    $senderExit = $sender.ExitCode

    if (-not $agent.WaitForExit(5000)) {
        throw 'agent did not exit after the sender sent Bye'
    }
    $agentExit = $agent.ExitCode

    $senderText = (Read-Log $senderOut) + (Read-Log $senderErr)
    $agentText = (Read-Log $agentOut) + (Read-Log $agentErr)

    $failures = [System.Collections.Generic.List[string]]::new()
    if ($senderExit -ne 0) { $failures.Add("sender exit code $senderExit (expected 0)") }
    if ($agentExit -ne 0) { $failures.Add("agent exit code $agentExit (expected 0)") }
    if ($senderText -notmatch 'connected go=\d+x\d+ msi=\d+x\d+') { $failures.Add('sender log lacks the handshake geometry line') }
    if ($senderText -notmatch 'session closed reason=2') { $failures.Add('sender log lacks graceful --seconds shutdown (reason=2)') }
    if ($senderText -notmatch 'pongs=[1-9]\d*') { $failures.Add('sender log shows no Pong responses') }
    if ($agentText -notmatch 'hello speed=') { $failures.Add('agent log lacks the Hello/token handshake') }
    if ($agentText -notmatch 'client closed ok=true') { $failures.Add('agent did not close the client cleanly') }

    if ($failures.Count -gt 0) {
        throw ("smoke test failed: " + ($failures -join '; ') +
            "`nsender stdout:`n$(Read-Log $senderOut)`nsender stderr:`n$(Read-Log $senderErr)`nagent stdout:`n$(Read-Log $agentOut)`nagent stderr:`n$(Read-Log $agentErr)")
    }

    Write-Host "smoke ok: agent<->sender handshake, heartbeat and Bye over 127.0.0.1:$port (2s)"
}
finally {
    foreach ($proc in @($sender, $agent)) {
        if ($null -ne $proc) {
            try {
                if (-not $proc.HasExited) {
                    Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue
                    [void]$proc.WaitForExit(2000)
                }
            } catch { }
        }
    }
    if ($KeepLogs) {
        Write-Host "smoke logs: $logDir"
    } else {
        Remove-Item -LiteralPath $logDir -Recurse -Force -ErrorAction SilentlyContinue
    }
}
